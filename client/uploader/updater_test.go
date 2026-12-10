package main

import (
	"archive/zip"
	"bytes"
	"context"
	"io"
	"log"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"
)

func TestCompareSemver(t *testing.T) {
	cases := []struct {
		a, b string
		want int
		ok   bool
	}{
		{"0.3.0", "0.3.0", 0, true},
		{"v0.4.0", "0.3.0", 1, true},
		{"0.3.1", "v0.3.0", 1, true},
		{"1.0.0", "0.99.99", 1, true},
		{"0.2.9", "0.3.0", -1, true},
		{"0.3.0-rc.1", "0.3.0", 0, false},
		{"latest", "0.3.0", 0, false},
		{"0.3", "0.3.0", 0, false},
	}
	for _, tc := range cases {
		got, ok := compareSemver(tc.a, tc.b)
		if ok != tc.ok || got != tc.want {
			t.Errorf("compareSemver(%q, %q) = (%d, %v), want (%d, %v)", tc.a, tc.b, got, ok, tc.want, tc.ok)
		}
	}
}

func TestDetectInstallLayout(t *testing.T) {
	tmp := t.TempDir()

	macExe := filepath.Join(tmp, "plugins", "gamecap.plugin", "Contents", "MacOS", "gamecap-uploader")
	got := detectInstallLayout(macExe, "darwin")
	if got.Kind != layoutMacBundle || got.BundleDir != filepath.Join(tmp, "plugins", "gamecap.plugin") {
		t.Fatalf("mac layout = %+v", got)
	}

	winStdRoot := filepath.Join(tmp, "std", "gamecap")
	if err := os.MkdirAll(filepath.Join(winStdRoot, "data"), 0o755); err != nil {
		t.Fatal(err)
	}
	winStdExe := filepath.Join(winStdRoot, "bin", "64bit", "gamecap-uploader.exe")
	got = detectInstallLayout(winStdExe, "windows")
	if got.Kind != layoutWindowsStandard || got.BinDir != filepath.Join(winStdRoot, "bin", "64bit") ||
		got.DataDir != filepath.Join(winStdRoot, "data") {
		t.Fatalf("windows standard layout = %+v", got)
	}

	winPortRoot := filepath.Join(tmp, "portable-obs")
	winPortExe := filepath.Join(winPortRoot, "obs-plugins", "64bit", "gamecap-uploader.exe")
	got = detectInstallLayout(winPortExe, "windows")
	if got.Kind != layoutWindowsPortable || got.BinDir != filepath.Join(winPortRoot, "obs-plugins", "64bit") ||
		got.DataDir != filepath.Join(winPortRoot, "data", "obs-plugins", "gamecap") {
		t.Fatalf("windows portable layout = %+v", got)
	}

	devExe := filepath.Join(tmp, "client", "uploader", "dist", "gamecap-uploader")
	if got := detectInstallLayout(devExe, "darwin"); got.Kind != layoutUnknown {
		t.Fatalf("dev mac layout = %+v, want unknown", got)
	}
	if got := detectInstallLayout(devExe+".exe", "windows"); got.Kind != layoutUnknown {
		t.Fatalf("dev win layout = %+v, want unknown", got)
	}
}

func TestParseWindowsProxy(t *testing.T) {
	gh, _ := url.Parse("https://github.com/sii-avalanche/gamecap/releases/latest")
	local, _ := url.Parse("http://127.0.0.1:8080/healthz")
	intranet, _ := url.Parse("http://mybox/healthz")

	u, err := parseWindowsProxy(gh, "127.0.0.1:7897", "localhost;127.*;<local>")
	if err != nil || u == nil || u.String() != "http://127.0.0.1:7897" {
		t.Fatalf("bare proxy = (%v, %v)", u, err)
	}
	if u, err := parseWindowsProxy(local, "127.0.0.1:7897", "localhost;127.*;<local>"); err != nil || u != nil {
		t.Fatalf("expected 127.0.0.1 bypass, got (%v, %v)", u, err)
	}
	if u, err := parseWindowsProxy(intranet, "127.0.0.1:7897", "<local>"); err != nil || u != nil {
		t.Fatalf("expected <local> bypass, got (%v, %v)", u, err)
	}

	u, err = parseWindowsProxy(gh, "http=127.0.0.1:8000;https=127.0.0.1:8443", "")
	if err != nil || u == nil || u.String() != "http://127.0.0.1:8443" {
		t.Fatalf("per-scheme https proxy = (%v, %v)", u, err)
	}
	u, err = parseWindowsProxy(gh, "socks=127.0.0.1:1080", "")
	if err != nil || u == nil || u.String() != "socks5://127.0.0.1:1080" {
		t.Fatalf("socks fallback = (%v, %v)", u, err)
	}
}

func TestParseScutilProxy(t *testing.T) {
	scutilOut := `<dictionary> {
  ExceptionsList : <array> {
    0 : *.local
    1 : 169.254/16
    2 : localhost
  }
  HTTPEnable : 1
  HTTPPort : 7897
  HTTPProxy : 127.0.0.1
  HTTPSEnable : 1
  HTTPSPort : 7897
  HTTPSProxy : 127.0.0.1
}
`
	gh, _ := url.Parse("https://github.com/sii-avalanche/gamecap")
	u, err := parseScutilProxy(gh, scutilOut)
	if err != nil || u == nil || u.String() != "http://127.0.0.1:7897" {
		t.Fatalf("scutil https = (%v, %v)", u, err)
	}
	loc, _ := url.Parse("https://myhost.local/x")
	if u, err := parseScutilProxy(loc, scutilOut); err != nil || u != nil {
		t.Fatalf("expected *.local bypass, got (%v, %v)", u, err)
	}
}

func makeZipBytes(t *testing.T, files map[string]string) []byte {
	t.Helper()
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for name, content := range files {
		hdr := &zip.FileHeader{Name: name, Method: zip.Deflate}
		hdr.SetMode(0o755)
		w, err := zw.CreateHeader(hdr)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(content)); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func TestUpdaterMacEndToEnd(t *testing.T) {
	tmp := t.TempDir()
	bundle := filepath.Join(tmp, "plugins", "gamecap.plugin")
	mustWrite(t, filepath.Join(bundle, "Contents", "MacOS", "gamecap"), "old-plugin")
	mustWrite(t, filepath.Join(bundle, "Contents", "MacOS", "gamecap-uploader"), "old-uploader")
	mustWrite(t, filepath.Join(bundle, "Contents", "Info.plist"), "0.3.0")

	zipBytes := makeZipBytes(t, map[string]string{
		"gamecap.plugin/Contents/MacOS/gamecap":          "new-plugin-0.4.0",
		"gamecap.plugin/Contents/MacOS/gamecap-uploader": "new-uploader-0.4.0",
		"gamecap.plugin/Contents/Info.plist":             "0.4.0",
		"gamecap.plugin/Contents/Resources/locale/a.ini": "hello",
	})

	var downloadHits atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/sii-avalanche/gamecap/releases/latest":
			w.Header().Set("Location", "https://github.com/sii-avalanche/gamecap/releases/tag/v0.4.0")
			w.WriteHeader(http.StatusFound)
		case "/sii-avalanche/gamecap/releases/download/v0.4.0/gamecap-0.4.0-macos-universal.zip":
			if downloadHits.Add(1) == 1 {
				w.WriteHeader(http.StatusGatewayTimeout)
				return
			}
			w.Write(zipBytes)
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()

	dataDir := filepath.Join(tmp, "data")
	u := &Updater{
		CurrentVersion: "0.3.0",
		Repo:           defaultReleaseRepo,
		BaseURL:        srv.URL,
		GOOS:           "darwin",
		Layout:         installLayout{Kind: layoutMacBundle, BundleDir: bundle},
		DataDir:        dataDir,
		Log:            log.New(io.Discard, "", 0),
		HTTP:           srv.Client(),
		RetryBackoff:   []time.Duration{time.Millisecond, time.Millisecond},
		enabled:        true,
	}

	if err := u.CheckAndStage(context.Background()); err != nil {
		t.Fatalf("CheckAndStage: %v", err)
	}
	if downloadHits.Load() != 2 {
		t.Fatalf("expected 1 retry (2 hits), got %d", downloadHits.Load())
	}
	if got := u.Status(); got.State != updateStateReady || got.Version != "0.4.0" {
		t.Fatalf("status = %+v, want ready 0.4.0", got)
	}

	// Active bundle must still be untouched before ApplyStaged.
	if got := string(mustRead(t, filepath.Join(bundle, "Contents", "MacOS", "gamecap"))); got != "old-plugin" {
		t.Fatalf("active plugin modified before ApplyStaged: %q", got)
	}

	if err := u.ApplyStaged(); err != nil {
		t.Fatalf("ApplyStaged: %v", err)
	}
	if got := string(mustRead(t, filepath.Join(bundle, "Contents", "MacOS", "gamecap"))); got != "new-plugin-0.4.0" {
		t.Fatalf("updated plugin = %q", got)
	}
	if got := string(mustRead(t, filepath.Join(bundle, "Contents", "MacOS", "gamecap-uploader"))); got != "new-uploader-0.4.0" {
		t.Fatalf("updated uploader = %q", got)
	}
	if got := string(mustRead(t, filepath.Join(bundle, "Contents", "Resources", "locale", "a.ini"))); got != "hello" {
		t.Fatalf("updated resource = %q", got)
	}
	if got := u.Status(); got.State != "" || got.Version != "" {
		t.Fatalf("status after apply = %+v, want empty", got)
	}
}

func TestUpdaterWindowsStandardAndPortable(t *testing.T) {
	zipBytes := makeZipBytes(t, map[string]string{
		"gamecap/bin/64bit/gamecap.dll":          "new-dll-0.4.0",
		"gamecap/bin/64bit/gamecap-uploader.exe": "new-exe-0.4.0",
		"gamecap/data/locale/en-US.ini":          "new-locale",
	})

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/sii-avalanche/gamecap/releases/latest":
			w.Header().Set("Location", "/sii-avalanche/gamecap/releases/tag/v0.4.0")
			w.WriteHeader(http.StatusFound)
		case "/sii-avalanche/gamecap/releases/download/v0.4.0/gamecap-0.4.0-windows-x64.zip":
			w.Write(zipBytes)
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()

	for _, kind := range []layoutKind{layoutWindowsStandard, layoutWindowsPortable} {
		tmp := t.TempDir()
		var layout installLayout
		if kind == layoutWindowsStandard {
			layout = installLayout{
				Kind:    layoutWindowsStandard,
				BinDir:  filepath.Join(tmp, "gamecap", "bin", "64bit"),
				DataDir: filepath.Join(tmp, "gamecap", "data"),
			}
		} else {
			layout = installLayout{
				Kind:    layoutWindowsPortable,
				BinDir:  filepath.Join(tmp, "obs", "obs-plugins", "64bit"),
				DataDir: filepath.Join(tmp, "obs", "data", "obs-plugins", "gamecap"),
			}
		}
		mustWrite(t, filepath.Join(layout.BinDir, "gamecap.dll"), "old-dll")
		mustWrite(t, filepath.Join(layout.BinDir, "gamecap-uploader.exe"), "old-exe")
		mustWrite(t, filepath.Join(layout.DataDir, "locale", "en-US.ini"), "old-locale")
		mustWrite(t, filepath.Join(layout.DataDir, "stale.txt"), "remove-me")

		u := &Updater{
			CurrentVersion: "0.3.0",
			Repo:           defaultReleaseRepo,
			BaseURL:        srv.URL,
			GOOS:           "windows",
			Layout:         layout,
			DataDir:        filepath.Join(tmp, "data"),
			Log:            log.New(io.Discard, "", 0),
			HTTP:           srv.Client(),
			FileClosed:     func(string) bool { return true },
			enabled:        true,
		}
		if err := u.CheckAndStage(context.Background()); err != nil {
			t.Fatalf("kind=%d CheckAndStage: %v", kind, err)
		}
		if err := u.ApplyStaged(); err != nil {
			t.Fatalf("kind=%d ApplyStaged: %v", kind, err)
		}
		if got := string(mustRead(t, filepath.Join(layout.BinDir, "gamecap.dll"))); got != "new-dll-0.4.0" {
			t.Fatalf("kind=%d dll = %q", kind, got)
		}
		if got := string(mustRead(t, filepath.Join(layout.BinDir, "gamecap-uploader.exe"))); got != "new-exe-0.4.0" {
			t.Fatalf("kind=%d exe = %q", kind, got)
		}
		if got := string(mustRead(t, filepath.Join(layout.DataDir, "locale", "en-US.ini"))); got != "new-locale" {
			t.Fatalf("kind=%d locale = %q", kind, got)
		}
		if fileExists(filepath.Join(layout.DataDir, "stale.txt")) {
			t.Fatalf("kind=%d stale file survived update", kind)
		}
	}
}

func TestUpdaterSkipsSameOrOlderVersion(t *testing.T) {
	var downloads atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/sii-avalanche/gamecap/releases/latest" {
			w.Header().Set("Location", "https://github.com/sii-avalanche/gamecap/releases/tag/v0.3.0")
			w.WriteHeader(http.StatusFound)
			return
		}
		downloads.Add(1)
		http.NotFound(w, r)
	}))
	defer srv.Close()

	tmp := t.TempDir()
	bundle := filepath.Join(tmp, "plugins", "gamecap.plugin")
	os.MkdirAll(bundle, 0o755)
	u := &Updater{
		CurrentVersion: "0.3.0",
		Repo:           defaultReleaseRepo,
		BaseURL:        srv.URL,
		GOOS:           "darwin",
		Layout:         installLayout{Kind: layoutMacBundle, BundleDir: bundle},
		DataDir:        filepath.Join(tmp, "data"),
		Log:            log.New(io.Discard, "", 0),
		HTTP:           srv.Client(),
		enabled:        true,
	}
	if err := u.CheckAndStage(context.Background()); err != nil {
		t.Fatalf("CheckAndStage: %v", err)
	}
	if downloads.Load() != 0 {
		t.Fatalf("unexpected download for same version")
	}
	if got := u.Status(); got.State != "" {
		t.Fatalf("status = %+v, want empty", got)
	}
}

func TestUpdaterRecoversStagedAndCleansOld(t *testing.T) {
	tmp := t.TempDir()
	binDir := filepath.Join(tmp, "gamecap", "bin", "64bit")
	dataDir := filepath.Join(tmp, "gamecap", "data")
	os.MkdirAll(binDir, 0o755)
	os.MkdirAll(dataDir, 0o755)
	mustWrite(t, filepath.Join(binDir, "gamecap-uploader.exe.old"), "leftover")

	appData := filepath.Join(tmp, "appdata")
	// Older staged version should be deleted.
	mustWrite(t, filepath.Join(appData, "updates", "0.3.0", "gamecap", "bin", "64bit", "gamecap.dll"), "old")
	// Newer valid staged version should be recovered.
	newer := filepath.Join(appData, "updates", "0.4.0", "gamecap")
	mustWrite(t, filepath.Join(newer, "bin", "64bit", "gamecap.dll"), "dll")
	mustWrite(t, filepath.Join(newer, "bin", "64bit", "gamecap-uploader.exe"), "exe")
	os.MkdirAll(filepath.Join(newer, "data"), 0o755)

	u := &Updater{
		CurrentVersion: "0.3.0",
		GOOS:           "windows",
		Layout:         installLayout{Kind: layoutWindowsStandard, BinDir: binDir, DataDir: dataDir},
		DataDir:        appData,
		Log:            log.New(io.Discard, "", 0),
		enabled:        true,
	}
	u.CleanupOldFiles()

	if fileExists(filepath.Join(binDir, "gamecap-uploader.exe.old")) {
		t.Fatalf("leftover .old exe was not removed")
	}
	if dirExists(filepath.Join(appData, "updates", "0.3.0")) {
		t.Fatalf("stale 0.3.0 staged dir was not removed")
	}
	if got := u.Status(); got.State != updateStateReady || got.Version != "0.4.0" {
		t.Fatalf("recovered status = %+v, want ready 0.4.0", got)
	}

	// Turning auto_update off suppresses status and ApplyStaged.
	u.SetEnabled(false)
	if got := u.Status(); got.State != "" {
		t.Fatalf("disabled status = %+v, want empty", got)
	}
	if err := u.ApplyStaged(); err != nil {
		t.Fatalf("ApplyStaged while disabled: %v", err)
	}
	if !dirExists(filepath.Join(appData, "updates", "0.4.0")) {
		t.Fatalf("ApplyStaged ran even while disabled")
	}
}

func TestExtractZipRejectsTraversal(t *testing.T) {
	tmp := t.TempDir()
	zipPath := filepath.Join(tmp, "bad.zip")
	data := makeZipBytes(t, map[string]string{
		"../escape.txt": "evil",
	})
	if err := os.WriteFile(zipPath, data, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := extractZip(zipPath, filepath.Join(tmp, "out")); err == nil {
		t.Fatalf("expected zip-slip error, got nil")
	}
}

func TestConfigAutoUpdateDefault(t *testing.T) {
	tmp := t.TempDir()
	p := filepath.Join(tmp, "config.json")

	mustWrite(t, p, `{"server_url": "http://example.com"}`)
	cfg, err := LoadConfig(p)
	if err != nil || !cfg.AutoUpdateEnabled() {
		t.Fatalf("default AutoUpdateEnabled = %v (err=%v), want true", cfg.AutoUpdateEnabled(), err)
	}

	mustWrite(t, p, `{"auto_update": false}`)
	cfg, err = LoadConfig(p)
	if err != nil || cfg.AutoUpdateEnabled() {
		t.Fatalf("explicit false AutoUpdateEnabled = %v (err=%v), want false", cfg.AutoUpdateEnabled(), err)
	}
}

func mustWrite(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
}
