//go:build !windows

package main

import (
	"os"
	"syscall"
	"time"
)

// The recorder only runs on Windows; these fallbacks keep the uploader
// buildable and testable elsewhere.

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
	return syscall.Kill(pid, 0) == nil
}

func acquireSingleInstance(string) bool { return true }
