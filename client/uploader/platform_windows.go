//go:build windows

package main

import (
	"net/http"
	"net/url"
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

const (
	hkeyCurrentUser = uintptr(0x80000001)
	keyQueryValue   = 0x0001
	regSZ           = 1
	regExpandSZ     = 2
	regDword        = 4
)

func platformSystemProxy(req *http.Request) (*url.URL, error) {
	enabled, server, override, ok := readWindowsProxySettings()
	if !ok || !enabled || server == "" {
		return nil, nil
	}
	return parseWindowsProxy(req.URL, server, override)
}

func readWindowsProxySettings() (enabled bool, server, override string, ok bool) {
	advapi32 := syscall.NewLazyDLL("advapi32.dll")
	regOpenKeyEx := advapi32.NewProc("RegOpenKeyExW")
	regQueryValueEx := advapi32.NewProc("RegQueryValueExW")
	regCloseKey := advapi32.NewProc("RegCloseKey")

	subkey, err := syscall.UTF16PtrFromString(`Software\Microsoft\Windows\CurrentVersion\Internet Settings`)
	if err != nil {
		return false, "", "", false
	}
	var hkey uintptr
	r, _, _ := regOpenKeyEx.Call(hkeyCurrentUser, uintptr(unsafe.Pointer(subkey)), 0, keyQueryValue, uintptr(unsafe.Pointer(&hkey)))
	if r != 0 {
		return false, "", "", false
	}
	defer regCloseKey.Call(hkey)

	queryDword := func(name string) (uint32, bool) {
		p, err := syscall.UTF16PtrFromString(name)
		if err != nil {
			return 0, false
		}
		var typ, val uint32
		size := uint32(unsafe.Sizeof(val))
		r, _, _ := regQueryValueEx.Call(hkey, uintptr(unsafe.Pointer(p)), 0, uintptr(unsafe.Pointer(&typ)), uintptr(unsafe.Pointer(&val)), uintptr(unsafe.Pointer(&size)))
		if r != 0 || typ != regDword {
			return 0, false
		}
		return val, true
	}

	queryString := func(name string) string {
		p, err := syscall.UTF16PtrFromString(name)
		if err != nil {
			return ""
		}
		var typ, size uint32
		r, _, _ := regQueryValueEx.Call(hkey, uintptr(unsafe.Pointer(p)), 0, uintptr(unsafe.Pointer(&typ)), 0, uintptr(unsafe.Pointer(&size)))
		if r != 0 || (typ != regSZ && typ != regExpandSZ) || size < 2 {
			return ""
		}
		buf := make([]uint16, size/2)
		r, _, _ = regQueryValueEx.Call(hkey, uintptr(unsafe.Pointer(p)), 0, uintptr(unsafe.Pointer(&typ)), uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&size)))
		if r != 0 {
			return ""
		}
		return syscall.UTF16ToString(buf)
	}

	en, hasEn := queryDword("ProxyEnable")
	if !hasEn || en == 0 {
		return false, "", "", true
	}
	return true, queryString("ProxyServer"), queryString("ProxyOverride"), true
}
