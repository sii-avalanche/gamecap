// gamecap-uploader sends recorded sessions to the server and cleans up local
// files afterwards. It is started by the OBS plugin, runs as a separate
// process so that network problems can never disturb a recording, and exits
// on its own once OBS is gone and nothing is left to do.
package main

import (
	"context"
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"os/signal"
	"path/filepath"
	"time"
)

var version = "0.3.0"

func openLog(dataDir string) io.Writer {
	path := filepath.Join(dataDir, "uploader.log")
	if info, err := os.Stat(path); err == nil && info.Size() > 5<<20 {
		os.Remove(path + ".1")
		os.Rename(path, path+".1")
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		return os.Stderr
	}
	return io.MultiWriter(os.Stderr, f)
}

func modTime(path string) time.Time {
	info, err := os.Stat(path)
	if err != nil {
		return time.Time{}
	}
	return info.ModTime()
}

// waitForChange waits for `delay`, or less when the file at `path` is
// written meanwhile; it reports whether that happened.
func waitForChange(ctx context.Context, delay time.Duration, path string, since time.Time) bool {
	deadline := time.Now().Add(delay)
	for {
		step := time.Until(deadline)
		if step <= 0 {
			return false
		}
		if step > time.Second {
			step = time.Second
		}
		select {
		case <-ctx.Done():
			return false
		case <-time.After(step):
		}
		if !modTime(path).Equal(since) {
			return true
		}
	}
}

func main() {
	configPath := flag.String("config", "", "path to the plugin's config.json")
	parentPID := flag.Int("parent-pid", 0, "exit once this process is gone and all work is done")
	once := flag.Bool("once", false, "make a single pass and exit")
	showVersion := flag.Bool("version", false, "print the version and exit")
	flag.Parse()

	if *showVersion {
		fmt.Println(version)
		return
	}
	if *configPath == "" {
		fmt.Fprintln(os.Stderr, "usage: gamecap-uploader --config <config.json> [--parent-pid N] [--once]")
		os.Exit(2)
	}

	cfg, err := LoadConfig(*configPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "cannot read %s: %v\n", *configPath, err)
		os.Exit(1)
	}
	if !acquireSingleInstance(digest([]byte(cfg.DataDir))[:16]) {
		return // another instance already serves this data directory
	}

	os.MkdirAll(cfg.DataDir, 0o755)
	logger := log.New(openLog(cfg.DataDir), "", log.LstdFlags)
	logger.Printf("gamecap-uploader %s started (data dir %s, server %q, retention %d min)",
		version, cfg.DataDir, cfg.ServerURL, cfg.RetentionMinutes)

	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt)
	defer cancel()

	u := NewUploader(cfg, logger)
	var updater *Updater
	var updaterCancel context.CancelFunc
	updaterDone := make(chan struct{})
	if !*once {
		updater = NewUpdater(cfg.DataDir, cfg.AutoUpdateEnabled(), logger)
		u.UpdateStatus = updater.Status
		var updaterCtx context.Context
		updaterCtx, updaterCancel = context.WithCancel(ctx)
		go func() {
			defer close(updaterDone)
			updater.Run(updaterCtx)
		}()
	} else {
		close(updaterDone)
	}

	delay := 2 * time.Second
	var parentGoneSince time.Time
	parentExited := false
	for {
		// The settings file may be edited while we run.
		configAt := modTime(*configPath)
		if fresh, err := LoadConfig(*configPath); err == nil {
			u.SetConfig(fresh)
			if updater != nil {
				updater.SetEnabled(fresh.AutoUpdateEnabled())
			}
		}

		st := u.RunOnce(ctx)
		if *once || ctx.Err() != nil {
			break
		}

		if *parentPID != 0 && !processAlive(*parentPID) {
			parentExited = true
			if parentGoneSince.IsZero() {
				parentGoneSince = time.Now()
			}
			idle := !st.UploadPending && !st.RetentionPending
			stuck := st.Errors > 0 && time.Since(parentGoneSince) > 30*time.Minute
			if idle || u.Cfg.ServerURL == "" || stuck {
				break
			}
		}

		if st.Errors > 0 {
			if delay *= 2; delay > time.Minute {
				delay = time.Minute
			}
		} else {
			delay = 2 * time.Second
		}
		// New settings are tried at once, however long the wait after
		// errors has become: the user may just have corrected the token.
		if waitForChange(ctx, delay, *configPath, configAt) {
			delay = 2 * time.Second
		}
	}

	if updaterCancel != nil {
		updaterCancel()
		<-updaterDone
	}
	if updater != nil && parentExited && u.Cfg.AutoUpdateEnabled() {
		if err := updater.ApplyStaged(); err != nil {
			logger.Printf("auto-update: apply failed: %v", err)
		}
	}
	logger.Printf("gamecap-uploader exiting")
}
