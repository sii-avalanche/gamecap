package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"math/rand"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

// mockServer is an in-memory implementation of docs/upload-protocol.md. It
// doubles as the reference for the real server.
type mockServer struct {
	mu        sync.Mutex
	files     map[string][]byte // "sid/seg/kind"
	meta      map[string][]byte
	segments  map[string]json.RawMessage // "sid/seg" -> segment json, once completed
	sessions  map[string]sessionComplete
	putCalls  int
	corrupt   map[string]bool // corrupt this file once when it is completed
	failAll   bool
	full      bool // the disk is full: chunks are refused, everything else works
	bytesRecv map[string]int64

	token      string // when set, only requests with this token are taken
	oldServer  bool   // a server from before tokens: it does not know "hello"
	nickname   string // the nickname the last accepted request came with
	helloCalls int
}

func newMockServer() *mockServer {
	return &mockServer{
		files:     map[string][]byte{},
		meta:      map[string][]byte{},
		segments:  map[string]json.RawMessage{},
		sessions:  map[string]sessionComplete{},
		corrupt:   map[string]bool{},
		bytesRecv: map[string]int64{},
	}
}

func (m *mockServer) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.failAll {
		http.Error(w, "down", http.StatusServiceUnavailable)
		return
	}
	parts := strings.Split(strings.TrimPrefix(r.URL.Path, "/api/v1/"), "/")
	writeJSON := func(status int, v any) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(status)
		json.NewEncoder(w).Encode(v)
	}
	if m.token != "" {
		switch r.Header.Get("Authorization") {
		case "Bearer " + m.token:
		case "":
			writeJSON(http.StatusUnauthorized, map[string]string{"error": "a token is required", "code": "token_required"})
			return
		default:
			writeJSON(http.StatusUnauthorized, map[string]string{"error": "unknown token", "code": "token_unknown"})
			return
		}
	}
	m.nickname, _ = url.PathUnescape(r.Header.Get("X-Gamecap-Nickname"))
	if len(parts) == 1 && parts[0] == "hello" && r.Method == http.MethodPost && !m.oldServer {
		m.helloCalls++
		writeJSON(200, map[string]any{
			"tokens_required": m.token != "",
			"contributor":     map[string]string{"id": "abcd1234", "nickname": m.nickname},
		})
		return
	}
	body, _ := io.ReadAll(r.Body)

	switch {
	// PUT sessions/{sid}/meta
	case len(parts) == 3 && parts[0] == "sessions" && parts[2] == "meta" && r.Method == http.MethodPut:
		m.meta[parts[1]] = body
		w.WriteHeader(http.StatusNoContent)

	// sessions/{sid}/segments/{idx}/files/{kind}
	case len(parts) == 6 && parts[2] == "segments" && parts[4] == "files":
		key := parts[1] + "/" + parts[3] + "/" + parts[5]
		switch r.Method {
		case http.MethodGet:
			data, ok := m.files[key]
			if !ok {
				http.NotFound(w, r)
				return
			}
			writeJSON(200, fileStatus{Size: int64(len(data))})
		case http.MethodPut:
			m.putCalls++
			if r.ContentLength != int64(len(body)) {
				http.Error(w, "chunks must carry Content-Length", http.StatusLengthRequired)
				return
			}
			if m.full {
				writeJSON(http.StatusInsufficientStorage, map[string]any{"error": "not enough free disk space", "free_bytes": 0})
				return
			}
			offset, _ := strconv.ParseInt(r.URL.Query().Get("offset"), 10, 64)
			if offset != int64(len(m.files[key])) {
				writeJSON(http.StatusConflict, fileStatus{Size: int64(len(m.files[key]))})
				return
			}
			m.files[key] = append(m.files[key], body...)
			m.bytesRecv[key] += int64(len(body))
			writeJSON(200, fileStatus{Size: int64(len(m.files[key]))})
		case http.MethodDelete:
			delete(m.files, key)
			w.WriteHeader(http.StatusNoContent)
		default:
			http.Error(w, "method", http.StatusMethodNotAllowed)
		}

	// POST sessions/{sid}/segments/{idx}/complete
	case len(parts) == 5 && parts[2] == "segments" && parts[4] == "complete" && r.Method == http.MethodPost:
		var req segmentComplete
		if err := json.Unmarshal(body, &req); err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		var mismatch []string
		for kind, d := range req.Files {
			key := parts[1] + "/" + parts[3] + "/" + kind
			if m.corrupt[key] {
				m.corrupt[key] = false
				m.files[key] = append([]byte{}, m.files[key]...)
				m.files[key][0] ^= 0xFF
			}
			sum := sha256.Sum256(m.files[key])
			if int64(len(m.files[key])) != d.Size || hex.EncodeToString(sum[:]) != d.SHA256 {
				mismatch = append(mismatch, kind)
			}
		}
		if len(mismatch) > 0 {
			writeJSON(http.StatusUnprocessableEntity, completeError{Mismatch: mismatch})
			return
		}
		m.segments[parts[1]+"/"+parts[3]] = req.Segment
		w.WriteHeader(http.StatusNoContent)

	// POST sessions/{sid}/complete
	case len(parts) == 3 && parts[2] == "complete" && r.Method == http.MethodPost:
		var req sessionComplete
		if err := json.Unmarshal(body, &req); err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		m.sessions[parts[1]] = req
		w.WriteHeader(http.StatusNoContent)

	default:
		http.NotFound(w, r)
	}
}

type fixture struct {
	t        *testing.T
	root     string // data dir
	videoDir string
	server   *mockServer
	http     *httptest.Server
	up       *Uploader
	now      time.Time
	open     map[string]bool // videos "still being written"
	alive    map[int]bool
}

func newFixture(t *testing.T) *fixture {
	t.Helper()
	f := &fixture{
		t:        t,
		root:     t.TempDir(),
		videoDir: t.TempDir(),
		server:   newMockServer(),
		now:      time.Now(), // file mtimes are real, so the fake clock starts at the real time
		open:     map[string]bool{},
		alive:    map[int]bool{},
	}
	f.http = httptest.NewServer(f.server)
	t.Cleanup(f.http.Close)

	cfg := Config{ServerURL: f.http.URL, DataDir: f.root, RetentionMinutes: 10, DiskQuotaGB: 50, ClientID: "client-1"}
	f.up = NewUploader(cfg, log.New(io.Discard, "", 0))
	f.up.Client.ChunkSize = 1000
	f.up.Now = func() time.Time { return f.now }
	f.up.FileClosed = func(path string) bool { return !f.open[path] }
	f.up.ProcessAlive = func(pid int) bool { return f.alive[pid] }
	return f
}

func (f *fixture) sessionDir(sid string) string {
	return filepath.Join(f.root, "sessions", sid)
}

func randomBytes(seed int64, n int) []byte {
	b := make([]byte, n)
	rand.New(rand.NewSource(seed)).Read(b)
	return b
}

// addSegment writes the files of one closed segment and returns the video path.
func (f *fixture) addSegment(sid string, idx int, videoSize int) string {
	f.t.Helper()
	dir := f.sessionDir(sid)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		f.t.Fatal(err)
	}
	if !exists(filepath.Join(dir, "meta.json")) {
		meta := fmt.Sprintf(`{"session_id":%q,"obs_pid":4242}`, sid)
		os.WriteFile(filepath.Join(dir, "meta.json"), []byte(meta), 0o644)
	}
	video := filepath.Join(f.videoDir, fmt.Sprintf("%s-%d.mkv", sid, idx))
	base := fmt.Sprintf("seg_%05d", idx)
	must := func(err error) {
		if err != nil {
			f.t.Fatal(err)
		}
	}
	must(os.WriteFile(video, randomBytes(int64(idx)*7+1, videoSize), 0o644))
	must(os.WriteFile(filepath.Join(dir, base+".frames"), randomBytes(int64(idx)*7+2, 240), 0o644))
	must(os.WriteFile(filepath.Join(dir, base+".events"), randomBytes(int64(idx)*7+3, 480), 0o644))
	seg := map[string]any{
		"index": idx, "video_path": filepath.ToSlash(video), "video_file": filepath.Base(video),
		"frames_file": base + ".frames", "events_file": base + ".events", "frame_count": 10, "final": false,
	}
	raw, _ := json.Marshal(seg)
	must(os.WriteFile(filepath.Join(dir, base+".json"), raw, 0o644))
	return video
}

func (f *fixture) addManifest(sid string, segments int) {
	raw := fmt.Sprintf(`{"session_id":%q,"segment_count":%d}`, sid, segments)
	os.WriteFile(filepath.Join(f.sessionDir(sid), "manifest.json"), []byte(raw), 0o644)
}

func (f *fixture) run() Status {
	return f.up.RunOnce(context.Background())
}

func (f *fixture) serverFile(sid string, idx int, kind string) []byte {
	f.server.mu.Lock()
	defer f.server.mu.Unlock()
	return f.server.files[fmt.Sprintf("%s/%d/%s", sid, idx, kind)]
}

func sameFile(t *testing.T, path string, got []byte) {
	t.Helper()
	want, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(want, got) {
		t.Fatalf("%s: server copy differs (%d vs %d bytes)", filepath.Base(path), len(want), len(got))
	}
}

func TestUploadAndRetention(t *testing.T) {
	f := newFixture(t)
	v0 := f.addSegment("s1", 0, 3500) // several chunks
	v1 := f.addSegment("s1", 1, 1000) // exactly one chunk
	f.addManifest("s1", 2)

	st := f.run()
	if st.Errors != 0 || st.UploadPending {
		t.Fatalf("unexpected status %+v", st)
	}
	if !st.RetentionPending {
		t.Fatal("retention should be pending right after upload")
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	sameFile(t, v1, f.serverFile("s1", 1, "video"))
	sameFile(t, filepath.Join(f.sessionDir("s1"), "seg_00000.frames"), f.serverFile("s1", 0, "frames"))
	sameFile(t, filepath.Join(f.sessionDir("s1"), "seg_00001.events"), f.serverFile("s1", 1, "events"))
	if len(f.server.segments) != 2 {
		t.Fatalf("server sealed %d segments, want 2", len(f.server.segments))
	}
	done, ok := f.server.sessions["s1"]
	if !ok || done.Aborted || len(done.Segments) != 2 || string(done.Manifest) == "null" {
		t.Fatalf("session completion wrong: %+v", done)
	}
	if string(f.server.meta["s1"]) == "" {
		t.Fatal("meta not uploaded")
	}

	// Nothing is sent twice.
	puts := f.server.putCalls
	f.run()
	if f.server.putCalls != puts {
		t.Fatal("files were uploaded again")
	}

	// Before the retention period: everything still on disk.
	f.now = f.now.Add(9 * time.Minute)
	f.run()
	if !exists(v0) || !exists(f.sessionDir("s1")) {
		t.Fatal("files deleted before the retention period")
	}

	// After it: videos and the session directory are gone.
	f.now = f.now.Add(2 * time.Minute)
	st = f.run()
	if exists(v0) || exists(v1) || exists(f.sessionDir("s1")) {
		t.Fatal("files not deleted after the retention period")
	}
	if st.RetentionPending || st.UploadPending {
		t.Fatalf("nothing should be pending, got %+v", st)
	}
}

func TestResumePartialUpload(t *testing.T) {
	f := newFixture(t)
	v0 := f.addSegment("s1", 0, 5000)
	f.addManifest("s1", 1)
	want, _ := os.ReadFile(v0)
	f.server.files["s1/0/video"] = append([]byte{}, want[:2300]...) // from an interrupted run

	if st := f.run(); st.Errors != 0 {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	if got := f.server.bytesRecv["s1/0/video"]; got != 5000-2300 {
		t.Fatalf("resent %d bytes, want %d", got, 5000-2300)
	}
}

func TestLiveRecording(t *testing.T) {
	f := newFixture(t)
	f.alive[4242] = true
	v0 := f.addSegment("s1", 0, 1500)
	v1 := f.addSegment("s1", 1, 1500)
	f.open[v1] = true // OBS has not closed it yet

	st := f.run()
	if st.Errors != 0 || !st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	if f.serverFile("s1", 1, "video") != nil {
		t.Fatal("uploaded a video that is still being written")
	}
	if _, done := f.server.sessions["s1"]; done {
		t.Fatal("session completed while recording")
	}

	// Recording ends.
	f.open[v1] = false
	f.addManifest("s1", 2)
	f.alive[4242] = false
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	if done := f.server.sessions["s1"]; done.Aborted || len(done.Segments) != 2 {
		t.Fatalf("completion wrong: %+v", done)
	}
}

func TestCrashedRecording(t *testing.T) {
	f := newFixture(t)
	f.alive[4242] = true
	v0 := f.addSegment("s1", 0, 1200)
	// Unfinished tail: sidecars without a seg json.
	tail := filepath.Join(f.sessionDir("s1"), "seg_00001.frames")
	os.WriteFile(tail, []byte("partial"), 0o644)

	if st := f.run(); !st.UploadPending {
		t.Fatal("a live session must stay pending")
	}
	if _, done := f.server.sessions["s1"]; done {
		t.Fatal("completed while OBS is alive")
	}

	f.alive[4242] = false // OBS crashed
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	done := f.server.sessions["s1"]
	if !done.Aborted || len(done.Segments) != 1 || string(done.Manifest) != "null" {
		t.Fatalf("completion wrong: %+v", done)
	}

	// Retention removes the uploaded segment but keeps the tail for recovery.
	f.now = f.now.Add(11 * time.Minute)
	f.run()
	if exists(v0) {
		t.Fatal("uploaded video not deleted")
	}
	if !exists(tail) {
		t.Fatal("unfinished tail was deleted although it was never uploaded")
	}
}

func TestNoServerKeepsEverything(t *testing.T) {
	f := newFixture(t)
	cfg := f.up.Cfg
	cfg.ServerURL = ""
	f.up.SetConfig(cfg)
	v0 := f.addSegment("s1", 0, 800)
	f.addManifest("s1", 1)

	f.now = f.now.Add(24 * time.Hour)
	st := f.run()
	if st.UploadPending || st.RetentionPending || st.Errors != 0 {
		t.Fatalf("status %+v", st)
	}
	if !exists(v0) || !exists(filepath.Join(f.sessionDir("s1"), "seg_00000.events")) {
		t.Fatal("local files were deleted without a server")
	}
	if f.server.putCalls != 0 {
		t.Fatal("something was uploaded")
	}
}

func TestServerDownThenRecovers(t *testing.T) {
	f := newFixture(t)
	v0 := f.addSegment("s1", 0, 2500)
	f.addManifest("s1", 1)

	f.server.failAll = true
	st := f.run()
	if st.Errors == 0 || !st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	f.now = f.now.Add(time.Hour)
	f.run()
	if !exists(v0) {
		t.Fatal("deleted a video that was never uploaded")
	}

	f.server.failAll = false
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
}

// A server whose disk is full refuses chunks. Nothing is lost: the files stay
// on the recording machine and go up, from where they stopped, once the
// server has room again.
func TestServerDiskFullThenRoomAgain(t *testing.T) {
	f := newFixture(t)
	v0 := f.addSegment("s1", 0, 2500)
	v1 := f.addSegment("s1", 1, 1800)
	f.addManifest("s1", 2)
	f.up.Client.ChunkSize = 1000

	// The first segment's logs and part of its video are taken, then the disk fills up.
	f.server.mu.Lock()
	f.server.files["s1/0/video"] = append([]byte{}, mustRead(t, v0)[:1000]...)
	f.server.full = true
	f.server.mu.Unlock()

	st := f.run()
	if st.Errors == 0 || !st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	f.now = f.now.Add(time.Hour)
	f.run()
	if !exists(v0) || !exists(v1) {
		t.Fatal("deleted a video the server never confirmed")
	}

	f.server.mu.Lock()
	f.server.full = false
	f.server.mu.Unlock()
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	sameFile(t, v1, f.serverFile("s1", 1, "video"))
	if got := f.server.bytesRecv["s1/0/video"]; got != 1500 {
		t.Fatalf("resent what the server already had: %d bytes received, want 1500", got)
	}
}

func mustRead(t *testing.T, path string) []byte {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func TestCorruptedUploadIsResent(t *testing.T) {
	f := newFixture(t)
	v0 := f.addSegment("s1", 0, 2500)
	f.addManifest("s1", 1)
	f.server.corrupt["s1/0/video"] = true

	st := f.run()
	if st.Errors == 0 {
		t.Fatal("a digest mismatch must be reported")
	}
	if exists(filepath.Join(f.sessionDir("s1"), "seg_00000.uploaded")) {
		t.Fatal("segment marked uploaded despite the mismatch")
	}
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
}

func TestMissingVideoStillUploadsLogs(t *testing.T) {
	f := newFixture(t)
	v0 := f.addSegment("s1", 0, 900)
	f.addManifest("s1", 1)
	os.Remove(v0) // the user deleted the recording

	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	if f.serverFile("s1", 0, "events") == nil || f.serverFile("s1", 0, "video") != nil {
		t.Fatal("expected logs without a video")
	}
	if _, ok := f.server.sessions["s1"]; !ok {
		t.Fatal("session not completed")
	}
}

func (f *fixture) status() uploadState {
	f.t.Helper()
	var st uploadState
	raw, err := os.ReadFile(filepath.Join(f.root, statusFileName))
	if err != nil {
		f.t.Fatal(err)
	}
	if err := json.Unmarshal(raw, &st); err != nil {
		f.t.Fatal(err)
	}
	return st
}

func (f *fixture) configure(change func(*Config)) {
	cfg := f.up.Cfg
	change(&cfg)
	f.up.SetConfig(cfg)
}

func TestTokenAndNicknameGoWithEveryRequest(t *testing.T) {
	f := newFixture(t)
	f.server.token = "gc_right"
	f.configure(func(c *Config) { c.Token, c.Nickname = "gc_right", "小明 Ann" })
	v0 := f.addSegment("s1", 0, 2500)
	f.addManifest("s1", 1)

	// The server is asked before there is anything to send.
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	if f.server.nickname != "小明 Ann" {
		t.Fatalf("server saw nickname %q", f.server.nickname)
	}
	got := f.status()
	if got.State != stateOK || !got.TokensRequired || got.Nickname != "小明 Ann" || got.Pending != 0 || got.LastUploadUnix == 0 {
		t.Fatalf("status file %+v", got)
	}
	f.run()
	if f.server.helloCalls != 1 {
		t.Fatalf("asked the server %d times, want once", f.server.helloCalls)
	}
}

// A token the server does not know: the user is told why, nothing is sent
// and nothing is deleted, and the right token sends everything.
func TestWrongTokenIsReportedAndNothingIsLost(t *testing.T) {
	f := newFixture(t)
	f.server.token = "gc_right"
	v0 := f.addSegment("s1", 0, 2500)
	f.addManifest("s1", 1)

	for _, tc := range []struct{ token, code string }{{"", "token_required"}, {"gc_wrong", "token_unknown"}} {
		f.configure(func(c *Config) { c.Token, c.Nickname = tc.token, "ann" })
		st := f.run()
		if st.Errors == 0 || !st.UploadPending {
			t.Fatalf("token %q: status %+v", tc.token, st)
		}
		got := f.status()
		if got.State != stateRejected || got.Code != tc.code || got.Pending != 1 {
			t.Fatalf("token %q: status file %+v", tc.token, got)
		}
	}
	f.now = f.now.Add(24 * time.Hour)
	f.run()
	if f.server.putCalls != 0 || len(f.server.meta) != 0 {
		t.Fatal("something was sent without a good token")
	}
	if !exists(v0) {
		t.Fatal("deleted a video that was never uploaded")
	}

	f.configure(func(c *Config) { c.Token = "gc_right" })
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	if got := f.status(); got.State != stateOK || got.Code != "" || got.Message != "" || got.Pending != 0 {
		t.Fatalf("status file %+v", got)
	}
}

// A token that is turned off while uploads are going on.
func TestTokenRefusedLaterIsReported(t *testing.T) {
	f := newFixture(t)
	f.server.token = "gc_right"
	f.configure(func(c *Config) { c.Token, c.Nickname = "gc_right", "ann" })
	f.run()
	f.addSegment("s1", 0, 2500)
	f.addManifest("s1", 1)
	f.server.token = "gc_other"
	if st := f.run(); st.Errors == 0 {
		t.Fatalf("status %+v", st)
	}
	if got := f.status(); got.State != stateRejected || got.Code != "token_unknown" || got.Pending != 1 {
		t.Fatalf("status file %+v", got)
	}
}

func TestStatusFileSaysWhatIsWrong(t *testing.T) {
	f := newFixture(t)
	f.addSegment("s1", 0, 800)
	f.addManifest("s1", 1)

	f.server.failAll = true
	f.run()
	if got := f.status(); got.State != stateError || got.Pending != 1 || got.Message == "" {
		t.Fatalf("server in trouble: %+v", got)
	}
	f.http.Close()
	f.run()
	if got := f.status(); got.State != stateUnreachable || got.Pending != 1 {
		t.Fatalf("server gone: %+v", got)
	}
	f.configure(func(c *Config) { c.ServerURL = "" })
	f.run()
	if got := f.status(); got.State != stateNoServer || got.Message != "" {
		t.Fatalf("no server: %+v", got)
	}
}

// A server from before tokens neither knows the question nor asks for a token.
func TestOldServerStillTakesUploads(t *testing.T) {
	f := newFixture(t)
	f.server.oldServer = true
	f.configure(func(c *Config) { c.Token, c.Nickname = "gc_any", "ann" })
	v0 := f.addSegment("s1", 0, 800)
	f.addManifest("s1", 1)
	if st := f.run(); st.Errors != 0 || st.UploadPending {
		t.Fatalf("status %+v", st)
	}
	sameFile(t, v0, f.serverFile("s1", 0, "video"))
	if got := f.status(); got.State != stateOK || got.TokensRequired {
		t.Fatalf("status file %+v", got)
	}
}

func TestStatusFileIsWrittenWhenItChangesAndNowAndThen(t *testing.T) {
	f := newFixture(t)
	f.run()
	first := f.status()
	f.now = f.now.Add(10 * time.Second)
	f.run()
	if got := f.status(); got.UpdatedUnix != first.UpdatedUnix {
		t.Fatal("rewritten although nothing changed")
	}
	f.now = f.now.Add(2 * time.Minute)
	f.run()
	second := f.status()
	if second.UpdatedUnix == first.UpdatedUnix {
		t.Fatal("not refreshed after two minutes")
	}
	// Saved settings show in the status at once, also when nothing else changed.
	f.configure(func(c *Config) { c.SettingsStamp = 42 })
	f.now = f.now.Add(time.Second)
	f.run()
	if got := f.status(); got.SettingsStamp != 42 || got.UpdatedUnix == second.UpdatedUnix {
		t.Fatalf("status file %+v", got)
	}
}

func TestLoadConfigDefaults(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "config.json")
	os.WriteFile(path, []byte(`{"server_url":" http://example.test:8080/ ","data_dir":"","enabled":true,"token":" gc_x\n","nickname":" ann "}`), 0o644)
	cfg, err := LoadConfig(path)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.ServerURL != "http://example.test:8080" {
		t.Fatalf("server url %q", cfg.ServerURL)
	}
	if cfg.DataDir != dir || cfg.RetentionMinutes != 10 {
		t.Fatalf("defaults wrong: %+v", cfg)
	}
	if cfg.Token != "gc_x" || cfg.Nickname != "ann" {
		t.Fatalf("token %q nickname %q", cfg.Token, cfg.Nickname)
	}
}

func TestPlatformHelpers(t *testing.T) {
	if !processAlive(os.Getpid()) {
		t.Fatal("own process reported dead")
	}
	if fileClosed(filepath.Join(t.TempDir(), "missing")) {
		t.Fatal("a missing file is not a closed file")
	}
	if runtime.GOOS != "windows" {
		return
	}
	// While a writer holds the file it must not be considered closed.
	path := filepath.Join(t.TempDir(), "segment.mkv")
	w, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	w.Write([]byte("data"))
	if fileClosed(path) {
		t.Fatal("file reported closed while a writer has it open")
	}
	w.Close()
	if !fileClosed(path) {
		t.Fatal("file reported open after the writer closed it")
	}
}
