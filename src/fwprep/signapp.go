// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"debug/macho"
	"encoding/binary"
	"errors"
	"fmt"
	"sort"

	"github.com/blacktop/go-plist"
)

// dyld loads no code without a signature, and securityd answers keychain calls only for a
// program whose entitlements name an access group. ikernel does not check who signed. So
// unsigned programs get an ad-hoc signature, and an app's or extension's main program one with
// the entitlements a developer's signature would have. Layouts: XNU's osfmk/kern/cs_blobs.h.

// The team of the apps signed here. Fixed, so that an app keeps its keychain items when updated.
const team = "SIDELOADED"

const (
	cpuArm64        = 0x0100000c
	subtypeArm64e   = 2
	lcLoadDylib     = 0xc
	lcEncryption64  = 0x2c
	machoBuildVer   = 0x32
	platformIOSSim  = 7
	pageBits        = 14
	page            = 1 << pageBits
)

var (
	errNoArm64   = errors.New("it has no 64-bit ARM code")
	errSimulator = errors.New("it was built for the iOS Simulator; Density requires an arm64 iPhoneOS build")
	errEncrypted = errors.New("it is encrypted by the App Store; only decrypted IPA files can be installed")
	errMalformed = errors.New("malformed program")
)

type loadCommand struct {
	at, id, size uint32
}

// program is one thin arm64 Mach-O file.
type program struct {
	b         []byte
	commands  []loadCommand
	linkedit  uint32 // offset of its load command; 0: none
	signature uint32 // offset of its load command; 0: none
	first     uint32 // offset of the first content after the load commands
	textSize  uint64
}

func isMachO(b []byte) bool {
	if len(b) < 32 {
		return false
	}
	if binary.LittleEndian.Uint32(b) == macho.Magic64 {
		return true
	}
	// A Java class file starts the same way as a universal binary, but has a large version there.
	return binary.BigEndian.Uint32(b) == macho.MagicFat && binary.BigEndian.Uint32(b[4:]) < 20
}

// arm64Slice returns a copy of the part for iOS apps.
func arm64Slice(b []byte) ([]byte, error) {
	if binary.LittleEndian.Uint32(b) == macho.Magic64 {
		if binary.LittleEndian.Uint32(b[4:]) != cpuArm64 {
			return nil, errNoArm64
		}
		return append([]byte(nil), b...), nil
	}
	var found []byte
	for i := 0; i < int(binary.BigEndian.Uint32(b[4:])); i++ {
		at := 8 + i*20
		if at+20 > len(b) {
			return nil, errMalformed
		}
		if binary.BigEndian.Uint32(b[at:]) != cpuArm64 {
			continue
		}
		start, size := uint64(binary.BigEndian.Uint32(b[at+8:])), uint64(binary.BigEndian.Uint32(b[at+12:]))
		if start+size > uint64(len(b)) || size < 32 {
			return nil, errMalformed
		}
		// Apps are arm64; arm64e is for the system's own programs.
		if found == nil || binary.BigEndian.Uint32(b[at+4:])&0xff != subtypeArm64e {
			found = b[start : start+size]
		}
	}
	if found == nil {
		return nil, errNoArm64
	}
	return append([]byte(nil), found...), nil
}

func parseProgram(b []byte) (*program, error) {
	le := binary.LittleEndian
	if len(b) < 32 || le.Uint32(b) != macho.Magic64 {
		return nil, errMalformed
	}
	p := &program{b: b, first: uint32(min(len(b), 1<<31))}
	end := uint64(32) + uint64(le.Uint32(b[20:]))
	if end > uint64(len(b)) {
		return nil, errMalformed
	}
	at := uint32(32)
	for i := uint32(0); i < le.Uint32(b[16:]); i++ {
		if uint64(at)+8 > end {
			return nil, errMalformed
		}
		c := loadCommand{at, le.Uint32(b[at:]), le.Uint32(b[at+4:])}
		if c.size < 8 || uint64(at)+uint64(c.size) > end {
			return nil, errMalformed
		}
		p.commands = append(p.commands, c)
		switch c.id {
		case lcSegment64:
			if c.size < 72 {
				return nil, errMalformed
			}
			name := string(bytes.TrimRight(b[at+8:at+24], "\x00"))
			if name == "__LINKEDIT" {
				p.linkedit = at
			}
			if name == "__TEXT" {
				p.textSize = le.Uint64(b[at+48:])
			}
			sections := le.Uint32(b[at+64:])
			if uint64(sections)*80+72 > uint64(c.size) {
				return nil, errMalformed
			}
			for s := uint32(0); s < sections; s++ {
				offset := le.Uint32(b[at+72+s*80+48:])
				if offset != 0 && offset < p.first {
					p.first = offset
				}
			}
			if fileOffset := le.Uint64(b[at+40:]); fileOffset != 0 && le.Uint64(b[at+48:]) != 0 && fileOffset < uint64(p.first) {
				p.first = uint32(fileOffset)
			}
		case lcCodeSignature:
			if c.size < 16 {
				return nil, errMalformed
			}
			p.signature = at
		case lcEncryption64:
			if c.size >= 24 && le.Uint32(b[at+16:]) != 0 {
				return nil, errEncrypted
			}
		case machoBuildVer:
			if c.size >= 24 && le.Uint32(b[at+8:]) == platformIOSSim {
				return nil, errSimulator
			}
		}
		at += c.size
	}
	return p, nil
}

// entitlements returns those its signature carries.
func (p *program) entitlements() map[string]any {
	if p.signature == 0 {
		return nil
	}
	le, be := binary.LittleEndian, binary.BigEndian
	start, size := uint64(le.Uint32(p.b[p.signature+8:])), uint64(le.Uint32(p.b[p.signature+12:]))
	if start+size > uint64(len(p.b)) || size < 12 {
		return nil
	}
	s := p.b[start : start+size]
	for i := uint64(0); i < uint64(be.Uint32(s[8:])); i++ {
		if 12+i*8+8 > size {
			return nil
		}
		at := uint64(be.Uint32(s[12+i*8+4:]))
		if at+8 > size || be.Uint32(s[at:]) != 0xfade7171 {
			continue
		}
		length := uint64(be.Uint32(s[at+4:]))
		if length < 8 || at+length > size {
			return nil
		}
		var values map[string]any
		if _, err := plist.Unmarshal(s[at+8:at+length], &values); err != nil {
			return nil
		}
		return values
	}
	return nil
}

func (p *program) signed() bool { return p.signature != 0 }

// addLibrary makes the program load one more library. It must be signed again after this.
func (p *program) addLibrary(name string) error {
	le := binary.LittleEndian
	at := 32 + le.Uint32(p.b[20:])
	size := uint32(align(uint64(24+len(name)+1), 8))
	if at+size > p.first {
		return errors.New("no room for a library in its header")
	}
	c := p.b[at : at+size]
	for _, x := range c {
		if x != 0 {
			return errors.New("no room for a library in its header")
		}
	}
	le.PutUint32(c[0:], lcLoadDylib)
	le.PutUint32(c[4:], size)
	le.PutUint32(c[8:], 24)
	le.PutUint32(c[16:], 0x10000)
	le.PutUint32(c[20:], 0x10000)
	copy(c[24:], name)
	le.PutUint32(p.b[16:], le.Uint32(p.b[16:])+1)
	le.PutUint32(p.b[20:], le.Uint32(p.b[20:])+size)
	return nil
}

func align(n, to uint64) uint64 { return (n + to - 1) &^ (to - 1) }

// sign returns the program with an ad-hoc signature in place of the one it may have.
// `values` are its entitlements, if any; `info` the Info.plist it is bound to.
func (p *program) sign(identifier string, values map[string]any, info []byte) ([]byte, error) {
	le := binary.LittleEndian
	if p.linkedit == 0 {
		return nil, errMalformed
	}
	b := p.b
	segment := b[p.linkedit:]
	start := le.Uint64(segment[40:])
	var limit uint64
	at := p.signature
	if at != 0 {
		limit = uint64(le.Uint32(b[at+8:]))
	} else {
		limit = align(start+le.Uint64(segment[48:]), 16)
		at = 32 + le.Uint32(b[20:])
		if uint64(at)+16 > uint64(p.first) {
			return nil, errors.New("no room for a signature in its header")
		}
		for _, x := range b[at : at+16] {
			if x != 0 {
				return nil, errors.New("no room for a signature in its header")
			}
		}
		le.PutUint32(b[16:], le.Uint32(b[16:])+1)
		le.PutUint32(b[20:], le.Uint32(b[20:])+16)
	}
	if limit < start || limit > uint64(len(b))+15 || limit >= 1<<32 {
		return nil, errMalformed
	}
	for uint64(len(b)) < limit {
		b = append(b, 0)
	}
	b = b[:limit]

	var xml, der []byte
	if values != nil {
		text, err := plist.Marshal(values, plist.XMLFormat)
		if err != nil {
			return nil, err
		}
		xml = blob(0xfade7171, text)
		body, err := derDictionary(values)
		if err != nil {
			return nil, err
		}
		der = blob(0xfade7172, tlv(0x70, append([]byte{2, 1, 1}, body...)))
	}
	requirements := blob(0xfade0c01, make([]byte, 4))

	pages := (limit + page - 1) / page
	owner := ""
	if values != nil {
		owner = team
	}
	const special, header, digest = 7, 88, sha256.Size
	names := len(identifier) + 1
	if owner != "" {
		names += len(owner) + 1
	}
	hashes := header + names + special*digest
	directorySize := hashes + int(pages)*digest
	count := 2
	total := directorySize + len(requirements)
	if values != nil {
		count, total = 4, total+len(xml)+len(der)
	}
	total += 12 + count*8
	size := align(uint64(total), 16)

	// The load commands are hashed too, so they are final first.
	le.PutUint32(b[at:], lcCodeSignature)
	le.PutUint32(b[at+4:], 16)
	le.PutUint32(b[at+8:], uint32(limit))
	le.PutUint32(b[at+12:], uint32(size))
	segment = b[p.linkedit:]
	le.PutUint64(segment[48:], limit+size-start)
	le.PutUint64(segment[32:], align(limit+size-start, page))

	d := make([]byte, directorySize)
	be := binary.BigEndian
	be.PutUint32(d[0:], 0xfade0c02)
	be.PutUint32(d[4:], uint32(directorySize))
	be.PutUint32(d[8:], 0x20400)
	be.PutUint32(d[12:], 2) // CS_ADHOC
	be.PutUint32(d[16:], uint32(hashes))
	be.PutUint32(d[20:], header)
	be.PutUint32(d[24:], special)
	be.PutUint32(d[28:], uint32(pages))
	be.PutUint32(d[32:], uint32(limit))
	d[36], d[37], d[39] = digest, 2, pageBits // SHA-256
	copy(d[header:], identifier)
	if owner != "" {
		be.PutUint32(d[48:], uint32(header+len(identifier)+1))
		copy(d[header+len(identifier)+1:], owner)
	}
	be.PutUint64(d[72:], p.textSize)
	if le.Uint32(b[12:]) == uint32(macho.TypeExec) {
		be.PutUint64(d[80:], 1) // CS_EXECSEG_MAIN_BINARY
	}
	put := func(slot int, content []byte) {
		if content != nil {
			sum := sha256.Sum256(content)
			copy(d[hashes+slot*digest:], sum[:])
		}
	}
	put(-1, info)
	put(-2, requirements)
	put(-5, xml)
	put(-7, der)
	for i := 0; i < int(pages); i++ {
		put(i, b[i*page:min(uint64(i+1)*page, limit)])
	}

	s := make([]byte, 12+count*8, size)
	be.PutUint32(s[0:], 0xfade0cc0)
	be.PutUint32(s[4:], uint32(total))
	be.PutUint32(s[8:], uint32(count))
	index := 0
	add := func(slot uint32, content []byte) {
		be.PutUint32(s[12+index*8:], slot)
		be.PutUint32(s[16+index*8:], uint32(len(s)))
		s = append(s, content...)
		index++
	}
	add(0, d)
	add(2, requirements)
	if values != nil {
		add(5, xml)
		add(7, der)
	}
	return append(b, s[:size]...), nil
}

func blob(magic uint32, content []byte) []byte {
	b := binary.BigEndian.AppendUint32(nil, magic)
	b = binary.BigEndian.AppendUint32(b, uint32(8+len(content)))
	return append(b, content...)
}

func tlv(tag byte, content []byte) []byte {
	n := len(content)
	b := []byte{tag}
	switch {
	case n < 0x80:
		b = append(b, byte(n))
	case n < 0x100:
		b = append(b, 0x81, byte(n))
	case n < 0x10000:
		b = append(b, 0x82, byte(n>>8), byte(n))
	default:
		b = append(b, 0x83, byte(n>>16), byte(n>>8), byte(n))
	}
	return append(b, content...)
}

func derDictionary(values map[string]any) ([]byte, error) {
	keys := make([]string, 0, len(values))
	for k := range values {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	var body []byte
	for _, k := range keys {
		v, err := derValue(values[k])
		if err != nil {
			return nil, err
		}
		body = append(body, tlv(0x30, append(tlv(0x0c, []byte(k)), v...))...)
	}
	return tlv(0xb0, body), nil
}

func derValue(v any) ([]byte, error) {
	integer := func(n int64) []byte {
		var b []byte
		for {
			b = append([]byte{byte(n)}, b...)
			if n >= -128 && n < 128 {
				return tlv(2, b)
			}
			n >>= 8
		}
	}
	switch v := v.(type) {
	case bool:
		if v {
			return []byte{1, 1, 0xff}, nil
		}
		return []byte{1, 1, 0}, nil
	case string:
		return tlv(0x0c, []byte(v)), nil
	case int64:
		return integer(v), nil
	case uint64:
		return integer(int64(v)), nil
	case []any:
		var body []byte
		for _, e := range v {
			d, err := derValue(e)
			if err != nil {
				return nil, err
			}
			body = append(body, d...)
		}
		return tlv(0x30, body), nil
	case map[string]any:
		return derDictionary(v)
	}
	return nil, fmt.Errorf("an entitlement of type %T", v)
}

// developerEntitlements adds what lets an app use the keychain, to those it has.
func developerEntitlements(old map[string]any, bundleID string) map[string]any {
	values := map[string]any{}
	for k, v := range old {
		values[k] = v
	}
	name := team + "." + bundleID
	values["application-identifier"] = name
	values["com.apple.developer.team-identifier"] = team
	if values["keychain-access-groups"] == nil {
		values["keychain-access-groups"] = []any{name}
	}
	return values
}
