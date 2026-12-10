package main

import (
	"archive/zip"
	"context"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	defaultReleaseRepo  = "sii-avalanche/gamecap"
	defaultReleaseBase  = "https://github.com"
	updateInitialDelay  = 5 * time.Second
	updateCheckInterval = 6 * time.Hour
	maxDownloadBytes    = 128 << 20
	maxExtractedBytes   = 256 << 20
	updateStateReady    = "ready"
	updateStateNoAccess = "permission_denied"
)

var releaseTagPattern = regexp.MustCompile(`/releases/tag/([^/?#]+)`)

type updateStatus struct {
	State   string // "", "ready", "permission_denied"
	Version string // e.g. "0.4.0"
}

type layoutKind int

const (
	layoutUnknown layoutKind = iota
	layoutMacBundle
	layoutWindowsStandard
	layoutWindowsPortable
)

type installLayout struct {
	Kind      layoutKind
	BundleDir string // macOS: .../gamecap.plugin
	BinDir    string // Windows: .../bin/64bit or .../obs-plugins/64bit
	DataDir   string // Windows: .../data or .../data/obs-plugins/gamecap
}

func (l installLayout) writableDirs() []string {
	switch l.Kind {
	case layoutMacBundle:
		return []string{filepath.Dir(l.BundleDir)}
	case layoutWindowsStandard, layoutWindowsPortable:
		return []string{l.BinDir, filepath.Dir(l.DataDir)}
	default:
		return nil
	}
}

func detectInstallLayout(exePath, goos string) installLayout {
	if exePath == "" {
		return installLayout{}
	}
	clean := filepath.Clean(exePath)
	dir := filepath.Dir(clean)

	switch goos {
	case "darwin":
		if filepath.Base(dir) != "MacOS" {
			return installLayout{}
		}
		contents := filepath.Dir(dir)
		if filepath.Base(contents) != "Contents" {
			return installLayout{}
		}
		bundle := filepath.Dir(contents)
		if !strings.HasSuffix(bundle, ".plugin") {
			return installLayout{}
		}
		return installLayout{Kind: layoutMacBundle, BundleDir: bundle}

	case "windows":
		if !strings.EqualFold(filepath.Base(dir), "64bit") {
			return installLayout{}
		}
		parent := filepath.Dir(dir)
		parentName := filepath.Base(parent)
		root := filepath.Dir(parent)
		if strings.EqualFold(parentName, "bin") {
			dataDir := filepath.Join(root, "data")
			if info, err := os.Stat(dataDir); err == nil && info.IsDir() {
				return installLayout{Kind: layoutWindowsStandard, BinDir: dir, DataDir: dataDir}
			}
			return installLayout{}
		}
		if strings.EqualFold(parentName, "obs-plugins") {
			return installLayout{
				Kind:    layoutWindowsPortable,
				BinDir:  dir,
				DataDir: filepath.Join(root, "data", "obs-plugins", "gamecap"),
			}
		}
	}
	return installLayout{}
}

func compareSemver(a, b string) (int, bool) {
	pa, ok := parseSemver(a)
	if !ok {
		return 0, false
	}
	pb, ok := parseSemver(b)
	if !ok {
		return 0, false
	}
	for i := 0; i < 3; i++ {
		if pa[i] < pb[i] {
			return -1, true
		}
		if pa[i] > pb[i] {
			return 1, true
		}
	}
	return 0, true
}

func parseSemver(s string) ([3]int, bool) {
	var out [3]int
	s = strings.TrimSpace(s)
	s = strings.TrimPrefix(s, "v")
	if s == "" || strings.ContainsAny(s, "-+") {
		return out, false
	}
	parts := strings.Split(s, ".")
	if len(parts) != 3 {
		return out, false
	}
	for i, p := range parts {
		if p == "" {
			return out, false
		}
		n, err := strconv.Atoi(p)
		if err != nil || n < 0 {
			return out, false
		}
		out[i] = n
	}
	return out, true
}

func systemProxyFunc(req *http.Request) (*url.URL, error) {
	if u, err := http.ProxyFromEnvironment(req); u != nil || err != nil {
		return u, err
	}
	return platformSystemProxy(req)
}

func parseWindowsProxy(reqURL *url.URL, server, override string) (*url.URL, error) {
	if reqURL == nil {
		return nil, nil
	}
	if matchWindowsProxyOverride(reqURL.Hostname(), override) {
		return nil, nil
	}
	server = strings.TrimSpace(server)
	if server == "" {
		return nil, nil
	}

	raw := ""
	if strings.Contains(server, "=") {
		byScheme := map[string]string{}
		for _, entry := range strings.Split(server, ";") {
			entry = strings.TrimSpace(entry)
			k, v, ok := strings.Cut(entry, "=")
			if !ok {
				continue
			}
			byScheme[strings.ToLower(strings.TrimSpace(k))] = strings.TrimSpace(v)
		}
		scheme := strings.ToLower(reqURL.Scheme)
		raw = byScheme[scheme]
		if raw == "" && scheme == "https" {
			raw = byScheme["http"]
		}
		if raw == "" {
			if socks := byScheme["socks"]; socks != "" {
				if !strings.Contains(socks, "://") {
					socks = "socks5://" + socks
				}
				raw = socks
			}
		}
	} else {
		raw = server
	}
	if raw == "" {
		return nil, nil
	}
	if !strings.Contains(raw, "://") {
		raw = "http://" + raw
	}
	return url.Parse(raw)
}

func matchWindowsProxyOverride(host, override string) bool {
	if host == "" || strings.TrimSpace(override) == "" {
		return false
	}
	host = strings.ToLower(host)
	for _, item := range strings.Split(override, ";") {
		pat := strings.ToLower(strings.TrimSpace(item))
		if pat == "" {
			continue
		}
		if pat == "<local>" {
			if !strings.Contains(host, ".") {
				return true
			}
			continue
		}
		if wildcardMatch(pat, host) {
			return true
		}
	}
	return false
}

func wildcardMatch(pattern, s string) bool {
	if pattern == "*" {
		return true
	}
	parts := strings.Split(pattern, "*")
	if len(parts) == 1 {
		return pattern == s
	}
	if !strings.HasPrefix(s, parts[0]) {
		return false
	}
	s = s[len(parts[0]):]
	for i := 1; i < len(parts)-1; i++ {
		idx := strings.Index(s, parts[i])
		if idx < 0 {
			return false
		}
		s = s[idx+len(parts[i]):]
	}
	return strings.HasSuffix(s, parts[len(parts)-1])
}

func parseScutilProxy(reqURL *url.URL, out string) (*url.URL, error) {
	if reqURL == nil {
		return nil, nil
	}
	vals := map[string]string{}
	var exceptions []string
	inExceptions := false
	for _, line := range strings.Split(out, "\n") {
		trimmed := strings.TrimSpace(line)
		if strings.HasPrefix(trimmed, "ExceptionsList") && strings.Contains(trimmed, "{") {
			inExceptions = true
			continue
		}
		if inExceptions {
			if trimmed == "}" {
				inExceptions = false
				continue
			}
			if _, v, ok := strings.Cut(trimmed, ":"); ok {
				if v = strings.TrimSpace(v); v != "" {
					exceptions = append(exceptions, v)
				}
			}
			continue
		}
		if k, v, ok := strings.Cut(trimmed, ":"); ok {
			vals[strings.TrimSpace(k)] = strings.TrimSpace(v)
		}
	}
	host := strings.ToLower(reqURL.Hostname())
	for _, ex := range exceptions {
		if wildcardMatch(strings.ToLower(ex), host) {
			return nil, nil
		}
	}

	pick := func(enableKey, hostKey, portKey string) (*url.URL, error) {
		if vals[enableKey] != "1" || vals[hostKey] == "" {
			return nil, nil
		}
		addr := vals[hostKey]
		if port := vals[portKey]; port != "" {
			addr += ":" + port
		}
		return url.Parse("http://" + addr)
	}
	if strings.EqualFold(reqURL.Scheme, "https") {
		if u, err := pick("HTTPSEnable", "HTTPSProxy", "HTTPSPort"); u != nil || err != nil {
			return u, err
		}
	}
	return pick("HTTPEnable", "HTTPProxy", "HTTPPort")
}

type Updater struct {
	CurrentVersion string
	Repo           string
	BaseURL        string
	GOOS           string
	Layout         installLayout
	DataDir        string
	Log            *log.Logger
	HTTP           *http.Client
	InitialDelay   time.Duration
	CheckInterval  time.Duration
	RetryBackoff   []time.Duration
	FileClosed     func(string) bool

	mu        sync.Mutex
	enabled   bool
	status    updateStatus
	stagedDir string
	stagedVer string
}

func NewUpdater(dataDir string, enabled bool, logger *log.Logger) *Updater {
	exePath, _ := os.Executable()
	if resolved, err := filepath.EvalSymlinks(exePath); err == nil {
		exePath = resolved
	}
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.Proxy = systemProxyFunc
	return &Updater{
		CurrentVersion: version,
		Repo:           defaultReleaseRepo,
		BaseURL:        defaultReleaseBase,
		GOOS:           runtime.GOOS,
		Layout:         detectInstallLayout(exePath, runtime.GOOS),
		DataDir:        dataDir,
		Log:            logger,
		HTTP:           &http.Client{Transport: transport, Timeout: 2 * time.Minute},
		InitialDelay:   updateInitialDelay,
		CheckInterval:  updateCheckInterval,
		RetryBackoff:   []time.Duration{2 * time.Second, 5 * time.Second},
		FileClosed:     fileClosed,
		enabled:        enabled,
	}
}

func (u *Updater) SetEnabled(enabled bool) {
	u.mu.Lock()
	defer u.mu.Unlock()
	u.enabled = enabled
	if !enabled {
		u.status = updateStatus{}
	} else if u.stagedVer != "" {
		u.status = updateStatus{State: updateStateReady, Version: u.stagedVer}
	}
}

func (u *Updater) IsEnabled() bool {
	u.mu.Lock()
	defer u.mu.Unlock()
	return u.enabled
}

func (u *Updater) Status() updateStatus {
	u.mu.Lock()
	defer u.mu.Unlock()
	return u.status
}

func (u *Updater) updatesRoot() string {
	return filepath.Join(u.DataDir, "updates")
}

// CleanupOldFiles removes backup files left over from a previous update
// (in particular gamecap-uploader.exe.old on Windows, which could not be
// unlinked while that process was still running) and any stale staging
// directories for versions <= CurrentVersion.
func (u *Updater) CleanupOldFiles() {
	switch u.Layout.Kind {
	case layoutMacBundle:
		parent := filepath.Dir(u.Layout.BundleDir)
		base := filepath.Base(u.Layout.BundleDir)
		removeMatching(parent, base+".old.")
		removeMatching(parent, base+".new.")
	case layoutWindowsStandard, layoutWindowsPortable:
		os.Remove(filepath.Join(u.Layout.BinDir, "gamecap-uploader.exe.old"))
		os.Remove(filepath.Join(u.Layout.BinDir, "gamecap-uploader.exe.new"))
		os.Remove(filepath.Join(u.Layout.BinDir, "gamecap.dll.old"))
		os.Remove(filepath.Join(u.Layout.BinDir, "gamecap.dll.new"))
		dataParent := filepath.Dir(u.Layout.DataDir)
		dataBase := filepath.Base(u.Layout.DataDir)
		removeMatching(dataParent, dataBase+".old.")
		removeMatching(dataParent, dataBase+".new.")
	}

	entries, err := os.ReadDir(u.updatesRoot())
	if err != nil {
		return
	}
	var bestVer, bestDir string
	for _, entry := range entries {
		if !entry.IsDir() {
			continue
		}
		name := entry.Name()
		full := filepath.Join(u.updatesRoot(), name)
		if strings.HasPrefix(name, ".") {
			os.RemoveAll(full)
			continue
		}
		cmp, ok := compareSemver(name, u.CurrentVersion)
		if !ok || cmp <= 0 || !u.validStaged(full) {
			os.RemoveAll(full)
			continue
		}
		if bestVer == "" {
			bestVer, bestDir = name, full
		} else if c, ok := compareSemver(name, bestVer); ok && c > 0 {
			os.RemoveAll(bestDir)
			bestVer, bestDir = name, full
		} else {
			os.RemoveAll(full)
		}
	}
	if bestVer != "" {
		u.mu.Lock()
		u.stagedVer = bestVer
		u.stagedDir = bestDir
		if u.enabled {
			u.status = updateStatus{State: updateStateReady, Version: bestVer}
		}
		u.mu.Unlock()
		u.Log.Printf("auto-update: found previously staged v%s", bestVer)
	}
}

func removeMatching(dir, prefix string) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	for _, e := range entries {
		if strings.HasPrefix(e.Name(), prefix) {
			os.RemoveAll(filepath.Join(dir, e.Name()))
		}
	}
}

// Run checks for updates shortly after startup and periodically thereafter
// until ctx is cancelled.
func (u *Updater) Run(ctx context.Context) {
	if u.Layout.Kind == layoutUnknown {
		return
	}
	u.CleanupOldFiles()

	if u.InitialDelay > 0 {
		select {
		case <-ctx.Done():
			return
		case <-time.After(u.InitialDelay):
		}
	}

	for {
		if u.IsEnabled() {
			if err := u.CheckAndStage(ctx); err != nil && ctx.Err() == nil {
				u.Log.Printf("auto-update: check failed: %v", err)
			}
		}
		interval := u.CheckInterval
		if interval <= 0 {
			interval = updateCheckInterval
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(interval):
		}
	}
}

func (u *Updater) CheckAndStage(ctx context.Context) error {
	if u.Layout.Kind == layoutUnknown {
		return nil
	}
	tag, err := u.resolveLatestTag(ctx)
	if err != nil {
		return err
	}
	remoteVer := strings.TrimPrefix(tag, "v")
	cmp, ok := compareSemver(remoteVer, u.CurrentVersion)
	if !ok {
		return fmt.Errorf("unexpected release tag %q", tag)
	}
	if cmp <= 0 {
		return nil
	}

	u.mu.Lock()
	alreadyStaged := u.stagedVer == remoteVer && u.stagedDir != "" && u.validStaged(u.stagedDir)
	u.mu.Unlock()
	if alreadyStaged {
		return nil
	}

	for _, dir := range u.Layout.writableDirs() {
		if !dirWritable(dir) {
			u.mu.Lock()
			u.status = updateStatus{State: updateStateNoAccess, Version: remoteVer}
			u.mu.Unlock()
			u.Log.Printf("auto-update: v%s is available, but %s is not writable; run the installer to update", remoteVer, dir)
			return nil
		}
	}

	asset, err := u.assetName(remoteVer)
	if err != nil {
		return err
	}
	downloadURL := fmt.Sprintf("%s/%s/releases/download/%s/%s", strings.TrimRight(u.BaseURL, "/"), u.Repo, tag, asset)

	root := u.updatesRoot()
	if err := os.MkdirAll(root, 0o755); err != nil {
		return err
	}
	zipPath := filepath.Join(root, fmt.Sprintf(".download-%s-%d.zip", remoteVer, os.Getpid()))
	extractDir := filepath.Join(root, fmt.Sprintf(".extract-%s-%d", remoteVer, os.Getpid()))
	defer os.Remove(zipPath)
	defer os.RemoveAll(extractDir)

	u.Log.Printf("auto-update: downloading v%s from %s", remoteVer, downloadURL)
	if err := u.downloadWithRetry(ctx, downloadURL, zipPath); err != nil {
		return err
	}
	if err := extractZip(zipPath, extractDir); err != nil {
		return fmt.Errorf("extract %s: %w", asset, err)
	}
	if !u.validStaged(extractDir) {
		return fmt.Errorf("downloaded archive %s is missing expected plugin files", asset)
	}

	finalDir := filepath.Join(root, remoteVer)
	os.RemoveAll(finalDir)
	if err := os.Rename(extractDir, finalDir); err != nil {
		return err
	}

	u.mu.Lock()
	oldDir := u.stagedDir
	u.stagedDir = finalDir
	u.stagedVer = remoteVer
	if u.enabled {
		u.status = updateStatus{State: updateStateReady, Version: remoteVer}
	}
	u.mu.Unlock()

	if oldDir != "" && oldDir != finalDir {
		os.RemoveAll(oldDir)
	}
	u.Log.Printf("auto-update: staged v%s (will install after OBS exits)", remoteVer)
	return nil
}

func (u *Updater) assetName(ver string) (string, error) {
	switch u.GOOS {
	case "darwin":
		return fmt.Sprintf("gamecap-%s-macos-universal.zip", ver), nil
	case "windows":
		return fmt.Sprintf("gamecap-%s-windows-x64.zip", ver), nil
	default:
		return "", fmt.Errorf("unsupported OS %q", u.GOOS)
	}
}

func (u *Updater) validStaged(dir string) bool {
	switch u.Layout.Kind {
	case layoutMacBundle:
		bundle := filepath.Join(dir, "gamecap.plugin")
		return fileExists(filepath.Join(bundle, "Contents", "MacOS", "gamecap")) &&
			fileExists(filepath.Join(bundle, "Contents", "MacOS", "gamecap-uploader")) &&
			fileExists(filepath.Join(bundle, "Contents", "Info.plist"))
	case layoutWindowsStandard, layoutWindowsPortable:
		root := filepath.Join(dir, "gamecap")
		return fileExists(filepath.Join(root, "bin", "64bit", "gamecap.dll")) &&
			fileExists(filepath.Join(root, "bin", "64bit", "gamecap-uploader.exe")) &&
			dirExists(filepath.Join(root, "data"))
	default:
		return false
	}
}

func (u *Updater) resolveLatestTag(ctx context.Context) (string, error) {
	latestURL := fmt.Sprintf("%s/%s/releases/latest", strings.TrimRight(u.BaseURL, "/"), u.Repo)
	noRedirectClient := &http.Client{
		Transport: u.HTTP.Transport,
		Timeout:   30 * time.Second,
		CheckRedirect: func(req *http.Request, via []*http.Request) error {
			return http.ErrUseLastResponse
		},
	}

	var lastErr error
	attempts := len(u.RetryBackoff) + 1
	for attempt := 0; attempt < attempts; attempt++ {
		if attempt > 0 {
			if err := sleepCtx(ctx, u.RetryBackoff[attempt-1]); err != nil {
				return "", err
			}
		}
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, latestURL, nil)
		if err != nil {
			return "", err
		}
		req.Header.Set("User-Agent", userAgent())
		resp, err := noRedirectClient.Do(req)
		if err != nil {
			lastErr = err
			continue
		}
		loc := resp.Header.Get("Location")
		finalURL := ""
		if resp.Request != nil && resp.Request.URL != nil {
			finalURL = resp.Request.URL.String()
		}
		status := resp.StatusCode
		io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
		resp.Body.Close()

		if status >= 500 {
			lastErr = fmt.Errorf("latest release check returned HTTP %d", status)
			continue
		}
		target := loc
		if target == "" {
			target = finalURL
		}
		if m := releaseTagPattern.FindStringSubmatch(target); len(m) == 2 {
			return m[1], nil
		}
		return "", fmt.Errorf("could not parse release tag from %q (HTTP %d)", target, status)
	}
	return "", lastErr
}

func (u *Updater) downloadWithRetry(ctx context.Context, downloadURL, destPath string) error {
	var lastErr error
	attempts := len(u.RetryBackoff) + 1
	for attempt := 0; attempt < attempts; attempt++ {
		if attempt > 0 {
			if err := sleepCtx(ctx, u.RetryBackoff[attempt-1]); err != nil {
				return err
			}
		}
		retryable, err := u.downloadOnce(ctx, downloadURL, destPath)
		if err == nil {
			return nil
		}
		lastErr = err
		if !retryable {
			return err
		}
	}
	return lastErr
}

func (u *Updater) downloadOnce(ctx context.Context, downloadURL, destPath string) (retryable bool, err error) {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, downloadURL, nil)
	if err != nil {
		return false, err
	}
	req.Header.Set("User-Agent", userAgent())
	resp, err := u.HTTP.Do(req)
	if err != nil {
		return true, err
	}
	defer resp.Body.Close()

	if resp.StatusCode >= 500 {
		return true, fmt.Errorf("download returned HTTP %d", resp.StatusCode)
	}
	if resp.StatusCode < 200 || resp.StatusCode > 299 {
		return false, fmt.Errorf("download returned HTTP %d", resp.StatusCode)
	}

	f, err := os.OpenFile(destPath, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o600)
	if err != nil {
		return false, err
	}
	n, copyErr := io.Copy(f, io.LimitReader(resp.Body, maxDownloadBytes+1))
	closeErr := f.Close()
	if copyErr != nil {
		os.Remove(destPath)
		return true, copyErr
	}
	if closeErr != nil {
		os.Remove(destPath)
		return false, closeErr
	}
	if n > maxDownloadBytes {
		os.Remove(destPath)
		return false, fmt.Errorf("download exceeded %d bytes", maxDownloadBytes)
	}
	return false, nil
}

// ApplyStaged installs any staged update into the plugin directory. The caller
// must ensure OBS has exited before calling this.
func (u *Updater) ApplyStaged() error {
	u.mu.Lock()
	enabled := u.enabled
	stagedDir := u.stagedDir
	stagedVer := u.stagedVer
	u.mu.Unlock()

	if !enabled || stagedDir == "" || stagedVer == "" {
		return nil
	}
	if cmp, ok := compareSemver(stagedVer, u.CurrentVersion); !ok || cmp <= 0 {
		return nil
	}
	if !u.validStaged(stagedDir) {
		return fmt.Errorf("staged directory %s is incomplete", stagedDir)
	}

	var err error
	switch u.Layout.Kind {
	case layoutMacBundle:
		err = u.applyMacBundle(stagedDir)
	case layoutWindowsStandard, layoutWindowsPortable:
		err = u.applyWindows(stagedDir)
	default:
		return nil
	}
	if err != nil {
		if errors.Is(err, os.ErrPermission) {
			u.mu.Lock()
			u.status = updateStatus{State: updateStateNoAccess, Version: stagedVer}
			u.mu.Unlock()
		}
		return err
	}

	os.RemoveAll(stagedDir)
	u.mu.Lock()
	u.stagedDir = ""
	u.stagedVer = ""
	u.status = updateStatus{}
	u.mu.Unlock()
	u.Log.Printf("auto-update: installed v%s (replaces v%s); active next time OBS starts", stagedVer, u.CurrentVersion)
	return nil
}

func (u *Updater) applyMacBundle(stagedDir string) error {
	src := filepath.Join(stagedDir, "gamecap.plugin")
	dest := u.Layout.BundleDir
	pid := os.Getpid()
	stagedLocal := fmt.Sprintf("%s.new.%d", dest, pid)
	backup := fmt.Sprintf("%s.old.%d", dest, pid)

	os.RemoveAll(stagedLocal)
	if err := copyTree(src, stagedLocal); err != nil {
		os.RemoveAll(stagedLocal)
		return err
	}
	_ = os.Chmod(filepath.Join(stagedLocal, "Contents", "MacOS", "gamecap"), 0o755)
	_ = os.Chmod(filepath.Join(stagedLocal, "Contents", "MacOS", "gamecap-uploader"), 0o755)

	os.RemoveAll(backup)
	hadDest := dirExists(dest)
	if hadDest {
		if err := os.Rename(dest, backup); err != nil {
			os.RemoveAll(stagedLocal)
			return err
		}
	}
	if err := os.Rename(stagedLocal, dest); err != nil {
		if hadDest {
			_ = os.Rename(backup, dest)
		}
		os.RemoveAll(stagedLocal)
		return err
	}
	if hadDest {
		os.RemoveAll(backup)
	}
	return nil
}

func (u *Updater) applyWindows(stagedDir string) error {
	srcRoot := filepath.Join(stagedDir, "gamecap")
	srcDLL := filepath.Join(srcRoot, "bin", "64bit", "gamecap.dll")
	srcExe := filepath.Join(srcRoot, "bin", "64bit", "gamecap-uploader.exe")
	srcData := filepath.Join(srcRoot, "data")

	destDLL := filepath.Join(u.Layout.BinDir, "gamecap.dll")
	destExe := filepath.Join(u.Layout.BinDir, "gamecap-uploader.exe")
	destData := u.Layout.DataDir

	// Wait briefly for Windows to finish releasing gamecap.dll after OBS exits.
	if u.FileClosed != nil && fileExists(destDLL) {
		deadline := time.Now().Add(5 * time.Second)
		for !u.FileClosed(destDLL) && time.Now().Before(deadline) {
			time.Sleep(100 * time.Millisecond)
		}
	}

	pid := os.Getpid()
	newDLL := destDLL + ".new"
	newExe := destExe + ".new"
	newData := fmt.Sprintf("%s.new.%d", destData, pid)
	oldDLL := destDLL + ".old"
	oldExe := destExe + ".old"
	oldData := fmt.Sprintf("%s.old.%d", destData, pid)

	cleanupNew := func() {
		os.Remove(newDLL)
		os.Remove(newExe)
		os.RemoveAll(newData)
	}
	cleanupNew()

	if err := copyFile(srcDLL, newDLL, 0o755); err != nil {
		cleanupNew()
		return err
	}
	if err := copyFile(srcExe, newExe, 0o755); err != nil {
		cleanupNew()
		return err
	}
	if err := copyTree(srcData, newData); err != nil {
		cleanupNew()
		return err
	}

	os.Remove(oldDLL)
	os.Remove(oldExe)
	os.RemoveAll(oldData)

	movedOldDLL, movedOldExe, movedOldData := false, false, false
	placedDLL, placedExe := false, false
	rollback := func() {
		if placedExe {
			os.Remove(destExe)
		}
		if placedDLL {
			os.Remove(destDLL)
		}
		if movedOldData {
			_ = os.Rename(oldData, destData)
		}
		if movedOldExe {
			_ = os.Rename(oldExe, destExe)
		}
		if movedOldDLL {
			_ = os.Rename(oldDLL, destDLL)
		}
		cleanupNew()
	}

	if fileExists(destDLL) {
		if err := os.Rename(destDLL, oldDLL); err != nil {
			rollback()
			return err
		}
		movedOldDLL = true
	}
	if fileExists(destExe) {
		if err := os.Rename(destExe, oldExe); err != nil {
			rollback()
			return err
		}
		movedOldExe = true
	}
	if dirExists(destData) {
		if err := os.Rename(destData, oldData); err != nil {
			rollback()
			return err
		}
		movedOldData = true
	}

	if err := os.Rename(newDLL, destDLL); err != nil {
		rollback()
		return err
	}
	placedDLL = true

	if err := os.Rename(newExe, destExe); err != nil {
		rollback()
		return err
	}
	placedExe = true

	if err := os.MkdirAll(filepath.Dir(destData), 0o755); err != nil {
		rollback()
		return err
	}
	if err := os.Rename(newData, destData); err != nil {
		rollback()
		return err
	}

	if movedOldDLL {
		os.Remove(oldDLL)
	}
	if movedOldData {
		os.RemoveAll(oldData)
	}
	// oldExe stays until next launch if this process is running from it.
	_ = os.Remove(oldExe)
	return nil
}

func extractZip(zipPath, destDir string) error {
	zr, err := zip.OpenReader(zipPath)
	if err != nil {
		return err
	}
	defer zr.Close()

	if err := os.MkdirAll(destDir, 0o755); err != nil {
		return err
	}
	cleanDest := filepath.Clean(destDir) + string(os.PathSeparator)

	var total int64
	for _, f := range zr.File {
		target := filepath.Join(destDir, filepath.FromSlash(f.Name))
		cleanTarget := filepath.Clean(target)
		if !strings.HasPrefix(cleanTarget, cleanDest) && cleanTarget != filepath.Clean(destDir) {
			return fmt.Errorf("archive entry escapes target directory: %q", f.Name)
		}
		if f.FileInfo().IsDir() {
			if err := os.MkdirAll(cleanTarget, 0o755); err != nil {
				return err
			}
			continue
		}
		if err := os.MkdirAll(filepath.Dir(cleanTarget), 0o755); err != nil {
			return err
		}
		rc, err := f.Open()
		if err != nil {
			return err
		}
		mode := f.Mode().Perm()
		if mode == 0 {
			mode = 0o644
		}
		out, err := os.OpenFile(cleanTarget, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
		if err != nil {
			rc.Close()
			return err
		}
		n, copyErr := io.Copy(out, io.LimitReader(rc, maxExtractedBytes-total+1))
		closeOut := out.Close()
		rc.Close()
		if copyErr != nil {
			return copyErr
		}
		if closeOut != nil {
			return closeOut
		}
		total += n
		if total > maxExtractedBytes {
			return fmt.Errorf("extracted archive exceeded %d bytes", maxExtractedBytes)
		}
	}
	return nil
}

func copyTree(src, dst string) error {
	return filepath.Walk(src, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(src, path)
		if err != nil {
			return err
		}
		target := filepath.Join(dst, rel)
		if info.IsDir() {
			return os.MkdirAll(target, info.Mode().Perm()|0o700)
		}
		if info.Mode()&os.ModeSymlink != 0 {
			link, err := os.Readlink(path)
			if err != nil {
				return err
			}
			return os.Symlink(link, target)
		}
		return copyFile(path, target, info.Mode().Perm())
	})
}

func copyFile(src, dst string, mode os.FileMode) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	out, err := os.OpenFile(dst, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		return err
	}
	return out.Close()
}

func dirWritable(dir string) bool {
	if dir == "" {
		return false
	}
	probe := filepath.Join(dir, fmt.Sprintf(".gamecap-write-test.%d", os.Getpid()))
	f, err := os.OpenFile(probe, os.O_CREATE|os.O_WRONLY|os.O_EXCL, 0o600)
	if err != nil {
		return false
	}
	f.Close()
	os.Remove(probe)
	return true
}

func fileExists(path string) bool {
	info, err := os.Stat(path)
	return err == nil && !info.IsDir()
}

func dirExists(path string) bool {
	info, err := os.Stat(path)
	return err == nil && info.IsDir()
}

func sleepCtx(ctx context.Context, d time.Duration) error {
	t := time.NewTimer(d)
	defer t.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-t.C:
		return nil
	}
}
