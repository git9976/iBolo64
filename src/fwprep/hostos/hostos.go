// SPDX-License-Identifier: GPL-3.0-or-later

// Package hostos stands in for os on Windows. It keeps the guest's files as ikernel reads
// them (src/ikernel/path.h): a symbolic link is a small file with the system attribute whose
// text is linkMark and the target, a character Windows forbids in names is stored as
// U+F000 + c, and a mode other than the usual one is in the extended attribute $LXMOD.
package hostos

import (
	"errors"
	"io"
	"io/fs"
	"os"
	"path"
	"strings"
	"sync"
	"time"

	"golang.org/x/sys/windows"
)

const linkMark = "!idw-link\n"
const maxLinks = 32

type (
	File     = os.File
	FileInfo = fs.FileInfo
	FileMode = fs.FileMode
	DirEntry = fs.DirEntry
	Root     = os.Root
)

const (
	O_RDONLY = os.O_RDONLY
	O_WRONLY = os.O_WRONLY
	O_RDWR   = os.O_RDWR
	O_CREATE = os.O_CREATE
	O_EXCL   = os.O_EXCL
	O_TRUNC  = os.O_TRUNC

	ModeSetuid  = fs.ModeSetuid
	ModeSetgid  = fs.ModeSetgid
	ModeSticky  = fs.ModeSticky
	ModeSymlink = fs.ModeSymlink
)

var (
	// '/' separates the names in every path; the command line may have either.
	Args        = slashed(os.Args)
	Stdin       = os.Stdin
	Stdout      = os.Stdout
	Stderr      = os.Stderr
	ErrExist    = os.ErrExist
	ErrNotExist = os.ErrNotExist
)

func Exit(code int)                         { os.Exit(code) }
func Getenv(name string) string             { return os.Getenv(name) }
func Getppid() int                          { return os.Getppid() }
func IsExist(err error) bool                { return os.IsExist(err) }
func IsNotExist(err error) bool             { return os.IsNotExist(err) }
func IsPermission(err error) bool           { return os.IsPermission(err) }
func NewFile(fd uintptr, name string) *File { return os.NewFile(fd, name) }

func slashed(args []string) []string {
	out := make([]string, len(args))
	for i, a := range args {
		out[i] = strings.ReplaceAll(a, `\`, "/")
	}
	return out
}

var workingDirectory = sync.OnceValue(func() string {
	wd, err := os.Getwd()
	if err != nil {
		panic(err)
	}
	return strings.ReplaceAll(strings.TrimPrefix(wd, `\\?\`), `\`, "/")
})

func encodeName(name string) string {
	var b strings.Builder
	for i, c := range name {
		last := i+1 == len(name)
		if c < 0x20 || strings.ContainsRune(`<>:"\|?*`, c) || last && (c == '.' || c == ' ') {
			c += 0xF000
		}
		b.WriteRune(c)
	}
	return b.String()
}

func decodeName(name string) string {
	return strings.Map(func(c rune) rune {
		if c > 0xF000 && c < 0xF080 {
			return c - 0xF000
		}
		return c
	}, name)
}

// split gives the drive and the names of a path, which "." and ".." are taken out of.
func split(p string) (drive string, names []string, err error) {
	if len(p) < 2 || p[1] != ':' {
		if strings.HasPrefix(p, "/") {
			return "", nil, &fs.PathError{Op: "open", Path: p, Err: windows.ERROR_PATH_NOT_FOUND}
		}
		p = path.Join(workingDirectory(), p)
	}
	drive = p[:2]
	if rest := strings.Trim(path.Clean("/"+p[2:]), "/"); rest != "" {
		names = strings.Split(rest, "/")
	}
	return drive, names, nil
}

func join(drive string, names []string) string {
	var b strings.Builder
	b.WriteString(`\\?\` + drive)
	for _, n := range names {
		b.WriteString(`\` + encodeName(n))
	}
	if len(names) == 0 {
		b.WriteString(`\`)
	}
	return b.String()
}

// Host is the Windows path of p, whose links are not followed.
func Host(p string) (string, error) {
	if strings.HasPrefix(p, `\\?\`) {
		return p, nil // the name of an open file
	}
	drive, names, err := split(p)
	if err != nil {
		return "", err
	}
	return join(drive, names), nil
}

func attributes(host string) (uint32, error) {
	w, err := windows.UTF16PtrFromString(host)
	if err != nil {
		return 0, err
	}
	return windows.GetFileAttributes(w)
}

func mayBeLink(a uint32) bool {
	return a&windows.FILE_ATTRIBUTE_SYSTEM != 0 && a&windows.FILE_ATTRIBUTE_DIRECTORY == 0
}

func readLink(host string) (string, bool) {
	f, err := os.Open(host)
	if err != nil {
		return "", false
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, 2048))
	if err != nil {
		return "", false
	}
	return strings.CutPrefix(string(b), linkMark)
}

// resolve is the Windows path of p with the links on the way followed, and the last name's
// too with follow. The last name need not exist.
func resolve(p string, follow bool) (string, error) {
	host, err := Host(p)
	if err != nil || strings.HasPrefix(p, `\\?\`) {
		return host, err
	}
	if a, err := attributes(host); err == nil && !(follow && mayBeLink(a)) {
		return host, nil
	}
	drive, pending, _ := split(p)
	var done []string
	for links := 0; len(pending) > 0; {
		name := pending[0]
		pending = pending[1:]
		if name == ".." {
			done = done[:max(len(done)-1, 0)]
			continue
		}
		here := join(drive, append(done, name))
		a, err := attributes(here)
		if err != nil && len(pending) > 0 {
			return "", &fs.PathError{Op: "open", Path: p, Err: err}
		}
		if err == nil && mayBeLink(a) && (follow || len(pending) > 0) {
			if target, ok := readLink(here); ok {
				if links++; links > maxLinks || strings.HasPrefix(target, "/") {
					// The guest's root is not known here.
					return "", &fs.PathError{Op: "open", Path: p, Err: windows.ERROR_PATH_NOT_FOUND}
				}
				var names []string
				for _, n := range strings.Split(target, "/") {
					if n != "" && n != "." {
						names = append(names, n)
					}
				}
				pending = append(names, pending...)
				continue
			}
		}
		done = append(done, name)
	}
	return join(drive, done), nil
}

type fileInfo struct {
	fs.FileInfo
	name string
	mode fs.FileMode
	size int64
}

func (i fileInfo) Name() string      { return i.name }
func (i fileInfo) Mode() fs.FileMode { return i.mode }
func (i fileInfo) Size() int64       { return i.size }

// wrap gives a file its guest name, kind and mode: the stored one, or else the usual one. A Mac's
// system is sealed by the modes its files have, which must keep what can be run.
func wrap(info fs.FileInfo, host string) fs.FileInfo {
	w := fileInfo{info, decodeName(info.Name()), 0o644, info.Size()}
	if info.IsDir() {
		w.mode = fs.ModeDir | 0o755
	} else if a, err := attributes(host); err == nil && mayBeLink(a) {
		if target, ok := readLink(host); ok {
			w.mode, w.size = fs.ModeSymlink|0o755, int64(len(target))
		}
	} else if info.Mode()&fs.ModeType != 0 {
		w.mode = info.Mode()
	}
	if w.mode&(fs.ModeType&^fs.ModeDir) == 0 {
		if stored, ok := storedMode(host); ok {
			w.mode = w.mode&fs.ModeDir | stored
		}
	}
	return w
}

func stat(p string, follow bool) (FileInfo, error) {
	host, err := resolve(p, follow)
	if err != nil {
		return nil, err
	}
	info, err := os.Lstat(host)
	if err != nil {
		return nil, err
	}
	return wrap(info, host), nil
}

func Stat(p string) (FileInfo, error)  { return stat(p, true) }
func Lstat(p string) (FileInfo, error) { return stat(p, false) }

func ReadDir(p string) ([]DirEntry, error) {
	host, err := resolve(p, true)
	if err != nil {
		return nil, err
	}
	entries, err := os.ReadDir(host)
	out := make([]DirEntry, 0, len(entries))
	for _, e := range entries {
		info, err := e.Info()
		if err != nil {
			return nil, err
		}
		out = append(out, fs.FileInfoToDirEntry(wrap(info, host+`\`+e.Name())))
	}
	return out, err
}

func Open(p string) (*File, error) { return OpenFile(p, O_RDONLY, 0) }

func OpenFile(p string, flag int, mode FileMode) (*File, error) {
	host, err := Host(p)
	if err != nil {
		return nil, err
	}
	var f *File
	if flag&O_CREATE != 0 && flag&O_EXCL != 0 {
		// The usual case when unpacking: no look at the directories first.
		f, err = os.OpenFile(host, flag, 0o666)
	}
	if f == nil && (err == nil || os.IsNotExist(err)) {
		if host, err = resolve(p, flag&O_EXCL == 0); err != nil {
			return nil, err
		}
		f, err = os.OpenFile(host, flag, 0o666)
	}
	if err != nil {
		return nil, err
	}
	if flag&O_CREATE != 0 && !usual(mode, false) {
		if err := SetMode(windows.Handle(f.Fd()), mode, false); err != nil {
			f.Close()
			return nil, &fs.PathError{Op: "chmod", Path: p, Err: err}
		}
	}
	return f, nil
}

// Create makes a sparse file: fwprep makes the disk image with it.
func Create(p string) (*File, error) {
	f, err := OpenFile(p, O_RDWR|O_CREATE|O_TRUNC, 0o644)
	if err != nil {
		return nil, err
	}
	var n uint32
	if err := windows.DeviceIoControl(windows.Handle(f.Fd()), windows.FSCTL_SET_SPARSE, nil, 0, nil, 0, &n, nil); err != nil {
		f.Close()
		return nil, &fs.PathError{Op: "set sparse", Path: p, Err: err}
	}
	return f, nil
}

func CreateTemp(dir, pattern string) (*File, error) {
	host, err := resolve(dir, true)
	if err != nil {
		return nil, err
	}
	// The last '*' marks where the random part goes and must stay.
	at := strings.LastIndex(pattern, "*")
	if at < 0 {
		at, pattern = len(pattern), pattern+"*"
	}
	return os.CreateTemp(host, encodeName(pattern[:at]+"-")+"*"+encodeName(pattern[at+1:]))
}

func ReadFile(p string) ([]byte, error) {
	host, err := resolve(p, true)
	if err != nil {
		return nil, err
	}
	return os.ReadFile(host)
}

func WriteFile(p string, data []byte, mode FileMode) error {
	f, err := OpenFile(p, O_WRONLY|O_CREATE|O_TRUNC, mode)
	if err != nil {
		return err
	}
	_, err = f.Write(data)
	return errors.Join(err, f.Close())
}

func OpenRoot(p string) (*Root, error) {
	host, err := resolve(p, true)
	if err != nil {
		return nil, err
	}
	return os.OpenRoot(host)
}

func DirFS(p string) fs.FS {
	host, err := resolve(p, true)
	if err != nil {
		host = p
	}
	return os.DirFS(host)
}

func Mkdir(p string, mode FileMode) error {
	host, err := Host(p)
	if err != nil {
		return err
	}
	err = os.Mkdir(host, 0o777)
	if os.IsNotExist(err) {
		if host, err = resolve(p, false); err == nil {
			err = os.Mkdir(host, 0o777)
		}
	}
	if err != nil || usual(mode, true) {
		return err
	}
	return Chmod(p, mode)
}

func MkdirAll(p string, mode FileMode) error {
	info, err := Stat(p)
	if err == nil {
		if info.IsDir() {
			return nil
		}
		return &fs.PathError{Op: "mkdir", Path: p, Err: windows.ERROR_DIRECTORY}
	}
	if parent := path.Dir(p); parent != p && parent != "." && len(parent) > 2 {
		if err := MkdirAll(parent, mode); err != nil {
			return err
		}
	}
	if err := Mkdir(p, mode); err != nil && !os.IsExist(err) {
		return err
	}
	return nil
}

func Remove(p string) error {
	host, err := resolve(p, false)
	if err != nil {
		return err
	}
	return os.Remove(host)
}

func RemoveAll(p string) error {
	host, err := resolve(p, false)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	return os.RemoveAll(host)
}

func pair(from, to string, op func(from, to string) error) error {
	a, err := resolve(from, false)
	if err != nil {
		return err
	}
	b, err := resolve(to, false)
	if err != nil {
		return err
	}
	return op(a, b)
}

func Rename(from, to string) error { return pair(from, to, os.Rename) }
func Link(from, to string) error   { return pair(from, to, os.Link) }

func Symlink(target, p string) error {
	host, err := resolve(p, false)
	if err != nil {
		return err
	}
	w, err := windows.UTF16PtrFromString(host)
	if err != nil {
		return err
	}
	h, err := windows.CreateFile(w, windows.GENERIC_WRITE, 0, nil, windows.CREATE_NEW, windows.FILE_ATTRIBUTE_SYSTEM, 0)
	if err != nil {
		return &fs.PathError{Op: "symlink", Path: p, Err: err}
	}
	f := os.NewFile(uintptr(h), host)
	_, err = f.WriteString(linkMark + target)
	return errors.Join(err, f.Close())
}

func Readlink(p string) (string, error) {
	host, err := resolve(p, false)
	if err != nil {
		return "", err
	}
	if a, err := attributes(host); err != nil {
		return "", &fs.PathError{Op: "readlink", Path: p, Err: err}
	} else if mayBeLink(a) {
		if target, ok := readLink(host); ok {
			return target, nil
		}
	}
	return "", &fs.PathError{Op: "readlink", Path: p, Err: windows.ERROR_INVALID_PARAMETER}
}

func Chtimes(p string, atime, mtime time.Time) error {
	host, err := resolve(p, true)
	if err != nil {
		return err
	}
	return os.Chtimes(host, atime, mtime)
}

func Chmod(p string, mode FileMode) error {
	host, err := resolve(p, true)
	if err != nil {
		return err
	}
	w, err := windows.UTF16PtrFromString(host)
	if err != nil {
		return err
	}
	a, err := windows.GetFileAttributes(w)
	if err != nil {
		return &fs.PathError{Op: "chmod", Path: p, Err: err}
	}
	h, err := windows.CreateFile(w, windows.FILE_READ_EA|windows.FILE_WRITE_EA,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE|windows.FILE_SHARE_DELETE, nil,
		windows.OPEN_EXISTING, windows.FILE_FLAG_BACKUP_SEMANTICS, 0)
	if err != nil {
		return &fs.PathError{Op: "chmod", Path: p, Err: err}
	}
	defer windows.CloseHandle(h)
	if err := SetMode(h, mode, a&windows.FILE_ATTRIBUTE_DIRECTORY != 0); err != nil {
		return &fs.PathError{Op: "chmod", Path: p, Err: err}
	}
	return nil
}
