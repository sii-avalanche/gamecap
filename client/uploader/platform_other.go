//go:build !windows

package main

import (
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"syscall"
	"time"
)

// fileClosed reports whether OBS has finished writing a video file. Nothing
// here stops a second process from opening a file that is still being
// written, so the test is that it has not changed for a moment: OBS hands a
// finished segment to its muxer, which completes the file within a fraction
// of a second.
func fileClosed(path string) bool {
	info, err := os.Stat(path)
	if err != nil {
		return false
	}
	return time.Since(info.ModTime()) > 2*time.Second
}

func processAlive(pid int) bool {
	if pid <= 0 {
		return false
	}
	err := syscall.Kill(pid, 0)
	// Not permitted means the process exists but belongs to someone else.
	return err == nil || err == syscall.EPERM
}

// acquireSingleInstance returns false when another uploader already serves
// the same data directory.
func acquireSingleInstance(name string) bool {
	path := filepath.Join(os.TempDir(), "gamecap-uploader-"+name+".lock")
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return true // cannot tell; run anyway
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		f.Close()
		return err != syscall.EWOULDBLOCK
	}
	// The file is intentionally kept open, and with it the lock, until the
	// process exits.
	singleInstanceLock = f
	return true
}

var singleInstanceLock *os.File

func platformSystemProxy(req *http.Request) (*url.URL, error) {
	if runtime.GOOS != "darwin" {
		return nil, nil
	}
	out, err := exec.Command("/usr/sbin/scutil", "--proxy").Output()
	if err != nil {
		return nil, nil
	}
	return parseScutilProxy(req.URL, string(out))
}
