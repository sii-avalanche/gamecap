//go:build windows

package main

import (
	"syscall"
	"unsafe"
)

const (
	processQueryLimitedInformation = 0x1000
	synchronize                    = 0x00100000
	waitTimeout                    = 258
	errorAlreadyExists             = syscall.Errno(183)
)

// fileClosed reports whether no other process has the file open, by asking
// for exclusive access. OBS's muxer keeps a segment open until it has
// finished writing it.
func fileClosed(path string) bool {
	p, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return false
	}
	h, err := syscall.CreateFile(p, syscall.GENERIC_READ, 0, nil, syscall.OPEN_EXISTING, syscall.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		return false
	}
	syscall.CloseHandle(h)
	return true
}

func processAlive(pid int) bool {
	if pid <= 0 {
		return false
	}
	h, err := syscall.OpenProcess(synchronize|processQueryLimitedInformation, false, uint32(pid))
	if err != nil {
		// Access denied means the process exists but belongs to someone
		// more privileged.
		return err == syscall.ERROR_ACCESS_DENIED
	}
	defer syscall.CloseHandle(h)
	ev, _ := syscall.WaitForSingleObject(h, 0)
	return ev == waitTimeout
}

// acquireSingleInstance returns false when another uploader already serves
// the same data directory.
func acquireSingleInstance(name string) bool {
	kernel32 := syscall.NewLazyDLL("kernel32.dll")
	createMutex := kernel32.NewProc("CreateMutexW")
	p, err := syscall.UTF16PtrFromString("Local\\gamecap-uploader-" + name)
	if err != nil {
		return true
	}
	h, _, callErr := createMutex.Call(0, 0, uintptr(unsafe.Pointer(p)))
	if h == 0 {
		return true // cannot tell; run anyway
	}
	// The handle is intentionally kept until the process exits.
	return callErr != errorAlreadyExists
}
