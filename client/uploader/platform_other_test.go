//go:build !windows

package main

import (
	"os"
	"os/exec"
	"testing"
)

// A second uploader for the same data directory must stand down. The lock
// belongs to the process, so the second attempt has to come from another one.
func TestSingleInstance(t *testing.T) {
	const name = "single-instance-test"
	if os.Getenv("GAMECAP_TEST_SECOND_INSTANCE") == "1" {
		if acquireSingleInstance(name) {
			os.Exit(0)
		}
		os.Exit(3)
	}
	if !acquireSingleInstance(name) {
		t.Fatal("the first instance was refused")
	}
	cmd := exec.Command(os.Args[0], "-test.run=^TestSingleInstance$")
	cmd.Env = append(os.Environ(), "GAMECAP_TEST_SECOND_INSTANCE=1")
	err := cmd.Run()
	if exit, ok := err.(*exec.ExitError); !ok || exit.ExitCode() != 3 {
		t.Fatalf("the second instance was not refused: %v", err)
	}
}

func TestProcessAlive(t *testing.T) {
	if !processAlive(os.Getpid()) {
		t.Fatal("this process is reported as gone")
	}
	if processAlive(0) || processAlive(-1) {
		t.Fatal("invalid pids are reported as alive")
	}
}
