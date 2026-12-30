// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/blacktop/go-plist"
)

// testProgram is the least an unsigned program needs here: __TEXT with one section, __LINKEDIT.
func testProgram(encrypted bool) []byte {
	le := binary.LittleEndian
	b := make([]byte, 2*page+100)
	le.PutUint32(b[0:], 0xfeedfacf)
	le.PutUint32(b[4:], cpuArm64)
	le.PutUint32(b[12:], 2)
	at := 32
	segment := func(name string, sections int, offset, size uint64) {
		le.PutUint32(b[at:], lcSegment64)
		le.PutUint32(b[at+4:], uint32(72+sections*80))
		copy(b[at+8:], name)
		le.PutUint64(b[at+32:], page)
		le.PutUint64(b[at+40:], offset)
		le.PutUint64(b[at+48:], size)
		le.PutUint32(b[at+64:], uint32(sections))
		if sections > 0 {
			le.PutUint32(b[at+72+48:], page)
		}
		at += 72 + sections*80
	}
	segment("__TEXT", 1, 0, 2*page)
	segment("__LINKEDIT", 0, 2*page, 100)
	commands := uint32(2)
	if encrypted {
		le.PutUint32(b[at:], lcEncryption64)
		le.PutUint32(b[at+4:], 24)
		le.PutUint32(b[at+16:], 1)
		at += 24
		commands++
	}
	le.PutUint32(b[16:], commands)
	le.PutUint32(b[20:], uint32(at-32))
	return b
}

func universal(slices map[uint32][]byte) []byte {
	be := binary.BigEndian
	b := make([]byte, page)
	be.PutUint32(b, 0xcafebabe)
	be.PutUint32(b[4:], uint32(len(slices)))
	i := 0
	for cpu, s := range slices {
		at := 8 + i*20
		be.PutUint32(b[at:], cpu)
		be.PutUint32(b[at+8:], uint32(len(b)))
		be.PutUint32(b[at+12:], uint32(len(s)))
		b = append(b, s...)
		i++
	}
	return b
}

type member struct {
	name, text string
	link       bool
}

func writeIPA(t *testing.T, members ...member) string {
	t.Helper()
	var b bytes.Buffer
	z := zip.NewWriter(&b)
	for _, m := range members {
		h := &zip.FileHeader{Name: m.name, Method: zip.Deflate}
		h.SetMode(0o644)
		if m.link {
			h.SetMode(fs.ModeSymlink | 0o755)
		}
		w, err := z.CreateHeader(h)
		if err != nil {
			t.Fatal(err)
		}
		w.Write([]byte(m.text))
	}
	z.Close()
	name := filepath.Join(filepath.ToSlash(slash(t.TempDir())), "a.ipa")
	if err := os.WriteFile(name, b.Bytes(), 0o644); err != nil {
		t.Fatal(err)
	}
	return name
}

func slash(s string) string { return strings.ReplaceAll(s, `\`, "/") }

func infoPlist(id, program string, more map[string]any) string {
	values := map[string]any{"CFBundleIdentifier": id, "CFBundleExecutable": program, "CFBundleName": "Name"}
	for k, v := range more {
		values[k] = v
	}
	b, _ := plist.Marshal(values, plist.XMLFormat)
	return string(b)
}

func testRoot(t *testing.T) string {
	root := slash(t.TempDir())
	for _, dir := range []string{"/private/var/containers/Bundle/Application", "/usr/libexec"} {
		if err := os.MkdirAll(root+dir, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	return root
}

// checkSignature checks the hashes of the pages and special slots, as a kernel would.
func checkSignature(t *testing.T, b []byte, info []byte) *program {
	t.Helper()
	p, err := parseProgram(b)
	if err != nil || !p.signed() {
		t.Fatalf("not signed: %v", err)
	}
	le, be := binary.LittleEndian, binary.BigEndian
	start := le.Uint32(b[p.signature+8:])
	if int(start+le.Uint32(b[p.signature+12:])) != len(b) {
		t.Fatal("the signature is not the end of the file")
	}
	s := b[start:]
	d := s[be.Uint32(s[16:]):]
	hashes := be.Uint32(d[16:])
	for i := uint32(0); i < be.Uint32(d[28:]); i++ {
		sum := sha256.Sum256(b[i*page : min((i+1)*page, start)])
		if !bytes.Equal(sum[:], d[hashes+i*32:][:32]) {
			t.Fatalf("hash of page %d", i)
		}
	}
	if sum := sha256.Sum256(info); info != nil && !bytes.Equal(sum[:], d[hashes-32:][:32]) {
		t.Fatal("hash of the Info.plist")
	}
	return p
}

func TestInstallApp(t *testing.T) {
	root := testRoot(t)
	info := infoPlist("org.example.a", "A", nil)
	fat := universal(map[uint32][]byte{7: make([]byte, 64), cpuArm64: testProgram(false)})
	ipa := writeIPA(t,
		member{name: "Payload/"},
		member{name: "Payload/A.app/Info.plist", text: info},
		member{name: "Payload/A.app/A", text: string(fat)},
		member{name: "Payload/A.app/Frameworks/L.dylib", text: string(testProgram(false))},
		member{name: "Payload/A.app/._A", text: "x"},
		member{name: "Payload/A.app/now", text: "Frameworks/L.dylib", link: true},
		member{name: "__MACOSX/Payload/B.app/A", text: "x"})
	service, library := slash(t.TempDir())+"/service", slash(t.TempDir())+"/library"
	old, err := parseProgram(testProgram(false))
	if err != nil {
		t.Fatal(err)
	}
	program, err := old.sign("service", map[string]any{"kept": true}, nil)
	if err := errors.Join(err, os.WriteFile(service, program, 0o644), os.WriteFile(library, testProgram(false), 0o644)); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err := prepareInstaller(root, service, library); err != nil {
			t.Fatal(err)
		}
	}
	put, _ := os.ReadFile(root + "/" + installer)
	s := checkSignature(t, put, nil)
	if e := s.entitlements(); e["kept"] != true || e["com.apple.private.coreservices.can-register-install-results"] != true {
		t.Fatal(e)
	}
	if last := s.commands[len(s.commands)-1]; last.id != lcLoadDylib || !bytes.Contains(put[last.at:last.at+last.size], []byte("/"+registrar)) {
		t.Fatal("the installer does not load the library")
	}
	put, _ = os.ReadFile(root + "/" + registrar)
	checkSignature(t, put, nil)
	name, id, err := queueApp(root, ipa, "1", true)
	if err != nil || name != "Name" || id != "org.example.a" {
		t.Fatal(name, id, err)
	}
	if _, err := os.Stat(root + "/" + installJobs + "/1"); err != nil {
		t.Fatal(err)
	}
	dir := root + "/" + inbox + "/1/Payload"
	b, err := os.ReadFile(dir + "/A.app/A")
	if err != nil {
		t.Fatal(err)
	}
	p := checkSignature(t, b, []byte(info))
	if p.entitlements()["application-identifier"] != team+".org.example.a" {
		t.Fatal(p.entitlements())
	}
	b, _ = os.ReadFile(dir + "/A.app/Frameworks/L.dylib")
	if checkSignature(t, b, nil).entitlements() != nil {
		t.Fatal("a library with entitlements")
	}
	if to, err := os.Readlink(dir + "/A.app/now"); err != nil || to != "Frameworks/L.dylib" {
		t.Fatal(to, err)
	}
	if _, err := os.Lstat(dir + "/A.app/._A"); err == nil {
		t.Fatal("._A unpacked")
	}
	if _, err := os.Stat(root + "/" + inbox + "/1.part"); err == nil {
		t.Fatal("work directory left")
	}
}

func TestInstallAppRefused(t *testing.T) {
	info := infoPlist("org.example.a", "A", nil)
	code := string(testProgram(false))
	for what, members := range map[string][]member{
		"encrypted": {{name: "Payload/A.app/Info.plist", text: info}, {name: "Payload/A.app/A", text: string(testProgram(true))}},
		"leads out": {{name: "Payload/A.app/Info.plist", text: info}, {name: "Payload/A.app/A", text: code},
			{name: "Payload/A.app/l", text: "../../x", link: true}},
		"invalid name":  {{name: "Payload/A.app/../../x", text: "x"}},
		"more than one": {{name: "Payload/A.app/A", text: "x"}, {name: "Payload/B.app/B", text: "x"}},
		"no app":        {{name: "x", text: "x"}},
		"belongs to": {{name: "Payload/A.app/Info.plist", text: infoPlist("com.apple.mobilesafari", "A", nil)},
			{name: "Payload/A.app/A", text: code}},
		"Simulator": {{name: "Payload/A.app/Info.plist", text: infoPlist("org.example.a", "A",
			map[string]any{"CFBundleSupportedPlatforms": []any{"iPhoneSimulator"}})}, {name: "Payload/A.app/A", text: code}},
		"iPhone": {{name: "Payload/A.app/Info.plist", text: infoPlist("org.example.a", "A",
			map[string]any{"CFBundleSupportedPlatforms": []any{"MacOSX"}})}, {name: "Payload/A.app/A", text: code}},
		"no 64-bit": {{name: "Payload/A.app/Info.plist", text: info}, {name: "Payload/A.app/A", text: "script"}},
	} {
		root := testRoot(t)
		_, _, err := queueApp(root, writeIPA(t, members...), "1", false)
		if err == nil || !strings.Contains(err.Error(), what) {
			t.Errorf("%s: %v", what, err)
		}
		if left, _ := os.ReadDir(root + "/" + inbox); len(left) != 0 {
			t.Errorf("%s: something is left", what)
		}
	}
}

func TestInstallAppDirectoryAndArchive(t *testing.T) {
	info := infoPlist("org.example.dir", "App", nil)
	code := testProgram(false)
	srcApp := filepath.Join(slash(t.TempDir()), "MyApp.app")
	if err := os.MkdirAll(srcApp, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := errors.Join(
		os.WriteFile(filepath.Join(srcApp, "Info.plist"), []byte(info), 0o644),
		os.WriteFile(filepath.Join(srcApp, "App"), code, 0o755),
		os.WriteFile(filepath.Join(srcApp, "._App"), []byte("junk"), 0o644),
	); err != nil {
		t.Fatal(err)
	}
	root := testRoot(t)
	name, id, err := queueApp(root, srcApp, "dir1", true)
	if err != nil || name != "Name" || id != "org.example.dir" {
		t.Fatal(name, id, err)
	}
	b, err := os.ReadFile(root + "/" + inbox + "/dir1/Payload/MyApp.app/App")
	if err != nil {
		t.Fatal(err)
	}
	checkSignature(t, b, []byte(info))
	if _, err := os.Lstat(root + "/" + inbox + "/dir1/Payload/MyApp.app/._App"); err == nil {
		t.Fatal("._App copied")
	}

	archive := filepath.Join(slash(t.TempDir()), "MyApp.xcarchive")
	archApp := filepath.Join(archive, "Products", "Applications", "MyApp.app")
	if err := os.MkdirAll(archApp, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := errors.Join(
		os.WriteFile(filepath.Join(archApp, "Info.plist"), []byte(info), 0o644),
		os.WriteFile(filepath.Join(archApp, "App"), code, 0o755),
	); err != nil {
		t.Fatal(err)
	}
	name, id, err = queueApp(root, archive, "arch1", false)
	if err != nil || name != "Name" || id != "org.example.dir" {
		t.Fatal(name, id, err)
	}
	b, err = os.ReadFile(root + "/" + inbox + "/arch1/Payload/MyApp.app/App")
	if err != nil {
		t.Fatal(err)
	}
	checkSignature(t, b, []byte(info))
}

func TestRefuseSimulatorMachO(t *testing.T) {
	le := binary.LittleEndian
	b := testProgram(false)
	cmds := le.Uint32(b[16:])
	size := le.Uint32(b[20:])
	at := 32 + size
	le.PutUint32(b[at:], machoBuildVer)
	le.PutUint32(b[at+4:], 24)
	le.PutUint32(b[at+8:], platformIOSSim)
	le.PutUint32(b[16:], cmds+1)
	le.PutUint32(b[20:], size+24)
	if _, err := parseProgram(b); !errors.Is(err, errSimulator) {
		t.Fatalf("expected errSimulator, got %v", err)
	}
}
