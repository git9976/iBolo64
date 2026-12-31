// SPDX-License-Identifier: GPL-3.0-or-later

package hostos

import (
	"encoding/binary"
	"io/fs"
	"unsafe"

	"golang.org/x/sys/windows"
)

// The names and the format, a little-endian word, are those Windows itself uses for the
// files of its Linux subsystem, so that one query returns them with the rest of a stat.
const (
	ModeAttribute = "$LXMOD"
	UIDAttribute  = "$LXUID"
	GIDAttribute  = "$LXGID"
)

var (
	ntdll         = windows.NewLazySystemDLL("ntdll.dll")
	ntSetEaFile   = ntdll.NewProc("NtSetEaFile")
	ntQueryEaFile = ntdll.NewProc("NtQueryEaFile")
)

// usual reports whether ikernel assumes the mode of a file without the attribute. What
// Windows reports for any file, 0666 and 0777, is not a mode someone chose.
func usual(mode fs.FileMode, dir bool) bool {
	if dir {
		return mode == 0o755 || mode == 0o777
	}
	return mode == 0o644 || mode == 0o666 || mode == 0
}

func SetMode(h windows.Handle, mode fs.FileMode, dir bool) error {
	bits := uint32(mode.Perm()) | 0o100000
	if dir {
		bits = uint32(mode.Perm()) | 0o040000
	}
	if mode&fs.ModeSetuid != 0 {
		bits |= 0o4000
	}
	if mode&fs.ModeSetgid != 0 {
		bits |= 0o2000
	}
	if mode&fs.ModeSticky != 0 {
		bits |= 0o1000
	}
	if usual(mode, dir) {
		if _, err := Attribute(h, ModeAttribute); err != nil {
			return nil
		}
	}
	return SetAttribute(h, ModeAttribute, bits)
}

// storedMode is what SetMode left on a file, if anything.
func storedMode(host string) (fs.FileMode, bool) {
	w, err := windows.UTF16PtrFromString(host)
	if err != nil {
		return 0, false
	}
	h, err := windows.CreateFile(w, windows.FILE_READ_EA,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE|windows.FILE_SHARE_DELETE, nil,
		windows.OPEN_EXISTING, windows.FILE_FLAG_BACKUP_SEMANTICS, 0)
	if err != nil {
		return 0, false
	}
	defer windows.CloseHandle(h)
	bits, err := Attribute(h, ModeAttribute)
	if err != nil {
		return 0, false
	}
	mode := fs.FileMode(bits & 0o777)
	if bits&0o4000 != 0 {
		mode |= fs.ModeSetuid
	}
	if bits&0o2000 != 0 {
		mode |= fs.ModeSetgid
	}
	if bits&0o1000 != 0 {
		mode |= fs.ModeSticky
	}
	return mode, true
}

func SetAttribute(h windows.Handle, name string, value uint32) error {
	// FILE_FULL_EA_INFORMATION
	b := make([]byte, 8, 8+len(name)+1+4)
	b[5] = byte(len(name))
	binary.LittleEndian.PutUint16(b[6:], 4)
	b = append(append(b, name...), 0)
	b = binary.LittleEndian.AppendUint32(b, value)
	var io windows.IO_STATUS_BLOCK
	status, _, _ := ntSetEaFile.Call(uintptr(h), uintptr(unsafe.Pointer(&io)), uintptr(unsafe.Pointer(&b[0])), uintptr(len(b)))
	if status != 0 {
		return windows.NTStatus(status)
	}
	return nil
}

func Attribute(h windows.Handle, name string) (uint32, error) {
	// FILE_GET_EA_INFORMATION
	list := make([]byte, 5, 5+len(name)+1)
	list[4] = byte(len(name))
	list = append(append(list, name...), 0)
	var b [64]byte
	var io windows.IO_STATUS_BLOCK
	status, _, _ := ntQueryEaFile.Call(uintptr(h), uintptr(unsafe.Pointer(&io)), uintptr(unsafe.Pointer(&b[0])), uintptr(len(b)),
		1, uintptr(unsafe.Pointer(&list[0])), uintptr(len(list)), 0, 1)
	if status != 0 {
		return 0, windows.NTStatus(status)
	}
	// An attribute the file lacks is returned with an empty value.
	at := 8 + int(b[5]) + 1
	if binary.LittleEndian.Uint16(b[6:]) != 4 || at+4 > len(b) {
		return 0, windows.ERROR_NOT_FOUND
	}
	return binary.LittleEndian.Uint32(b[at:]), nil
}
