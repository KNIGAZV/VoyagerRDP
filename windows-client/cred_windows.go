//go:build windows

// SPDX-License-Identifier: GPL-2.0-or-later
package main

import (
	"encoding/binary"
	"syscall"
	"unsafe"
)

const (
	credTypeGeneric         = 1
	credPersistSession      = 1
	credPersistLocalMachine = 2
)

type winCredential struct {
	Flags              uint32
	Type               uint32
	TargetName         *uint16
	Comment            *uint16
	LastWritten        syscall.Filetime
	CredentialBlobSize uint32
	CredentialBlob     *byte
	Persist            uint32
	AttributeCount     uint32
	Attributes         uintptr
	TargetAlias        *uint16
	UserName           *uint16
}

var (
	advapi32     = syscall.NewLazyDLL("advapi32.dll")
	pCredWriteW  = advapi32.NewProc("CredWriteW")
	pCredReadW   = advapi32.NewProc("CredReadW")
	pCredDeleteW = advapi32.NewProc("CredDeleteW")
	pCredFree    = advapi32.NewProc("CredFree")
)

func credTarget(host string) string {
	return "TERMSRV/" + host
}

func credSave(host, user, pass string, persist uint32) error {
	targetPtr, err := syscall.UTF16PtrFromString(credTarget(host))
	if err != nil {
		return err
	}
	userPtr, err := syscall.UTF16PtrFromString(user)
	if err != nil {
		return err
	}
	passUTF16, err := syscall.UTF16FromString(pass)
	if err != nil {
		return err
	}
	defer clear(passUTF16)
	// Strip trailing null terminator for CredentialBlob (UTF-16LE bytes).
	if len(passUTF16) > 0 {
		passUTF16 = passUTF16[:len(passUTF16)-1]
	}
	var blobPtr *byte
	var blobSize uint32
	if len(passUTF16) > 0 {
		blobPtr = (*byte)(unsafe.Pointer(&passUTF16[0]))
		blobSize = uint32(len(passUTF16) * 2)
	}
	c := winCredential{
		Type:               credTypeGeneric,
		TargetName:         targetPtr,
		CredentialBlobSize: blobSize,
		CredentialBlob:     blobPtr,
		Persist:            persist,
		UserName:           userPtr,
	}
	r, _, callErr := pCredWriteW.Call(uintptr(unsafe.Pointer(&c)), 0)
	if r == 0 {
		return callErr
	}
	return nil
}

func credLoad(host string) (user string, pass string, ok bool) {
	targetPtr, err := syscall.UTF16PtrFromString(credTarget(host))
	if err != nil {
		return "", "", false
	}
	var out *winCredential
	r, _, _ := pCredReadW.Call(uintptr(unsafe.Pointer(targetPtr)), credTypeGeneric, 0, uintptr(unsafe.Pointer(&out)))
	if r == 0 || out == nil {
		return "", "", false
	}
	defer pCredFree.Call(uintptr(unsafe.Pointer(out)))
	if out.UserName != nil {
		user = utf16PtrToString(out.UserName)
	}
	if out.CredentialBlob != nil && out.CredentialBlobSize >= 2 && out.CredentialBlobSize%2 == 0 {
		nBytes := int(out.CredentialBlobSize)
		rawBytes := unsafe.Slice(out.CredentialBlob, nBytes)
		units := make([]uint16, nBytes/2)
		for i := range units {
			units[i] = binary.LittleEndian.Uint16(rawBytes[i*2 : i*2+2])
		}
		pass = syscall.UTF16ToString(units)
		clear(units)
	}
	return user, pass, true
}

func credDelete(host string) {
	targetPtr, err := syscall.UTF16PtrFromString(credTarget(host))
	if err != nil {
		return
	}
	pCredDeleteW.Call(uintptr(unsafe.Pointer(targetPtr)), credTypeGeneric, 0)
}

// utf16PtrToString converts a NUL-terminated UTF-16 string (scan capped at 512 chars).
func utf16PtrToString(p *uint16) string {
	if p == nil {
		return ""
	}
	const maxUnits = 512
	units := make([]uint16, 0, 64)
	base := unsafe.Pointer(p)
	for i := 0; i < maxUnits; i++ {
		v := *(*uint16)(unsafe.Add(base, i*2))
		if v == 0 {
			break
		}
		units = append(units, v)
	}
	return syscall.UTF16ToString(units)
}
