package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// A recording whose OBS process still exists but whose files have not
// changed for this long is treated as dead (the pid was probably reused).
const staleSessionAge = 6 * time.Hour

// Uploader walks the session directories, uploads finished segments and
// removes local files once their retention period has passed.
type Uploader struct {
	Cfg    Config
	Client *Client
	Log    *log.Logger

	// Seams for tests.
	Now          func() time.Time
	FileClosed   func(path string) bool
	ProcessAlive func(pid int) bool
	UpdateStatus func() updateStatus

	metaSent    map[string]string // session id -> digest of the meta.json last sent
	quotaWarned time.Time

	greeted     bool        // the server has said that it takes our uploads
	state       uploadState // what the settings window is told
	written     uploadState // what the status file holds
	lastFailure string
	lastUpload  time.Time
}

// Status summarises one pass over all sessions.
type Status struct {
	UploadPending    bool // sessions that still have something to send
	RetentionPending bool // uploaded files waiting for their retention period
	Errors           int
}

func NewUploader(cfg Config, logger *log.Logger) *Uploader {
	return &Uploader{
		Cfg:          cfg,
		Client:       newClientFor(cfg),
		Log:          logger,
		Now:          time.Now,
		FileClosed:   fileClosed,
		ProcessAlive: processAlive,
		metaSent:     map[string]string{},
	}
}

// SetConfig applies a (re)loaded configuration.
func (u *Uploader) SetConfig(cfg Config) {
	if cfg.ServerURL != u.Cfg.ServerURL || cfg.ClientID != u.Cfg.ClientID || cfg.Token != u.Cfg.Token ||
		cfg.Nickname != u.Cfg.Nickname {
		chunk := u.Client.ChunkSize
		u.Client = newClientFor(cfg)
		u.Client.ChunkSize = chunk
		u.metaSent = map[string]string{}
		u.greeted = false
		u.lastFailure = ""
	}
	u.Cfg = cfg
}

func newClientFor(cfg Config) *Client {
	c := NewClient(cfg.ServerURL, cfg.ClientID)
	c.Token, c.Nickname = cfg.Token, cfg.Nickname
	return c
}

func (u *Uploader) RunOnce(ctx context.Context) Status {
	var st Status
	dirs, err := ListSessions(u.Cfg.SessionsDir())
	if err != nil {
		u.Log.Printf("cannot list sessions: %v", err)
		st.Errors++
		return st
	}

	// Before anything is sent the server is asked whether it takes it. A
	// wrong token is then known at once, not after the first recording.
	failed := false
	online := u.Cfg.ServerURL != ""
	if online && !u.greet(ctx) {
		online, failed = false, true
		st.Errors++
	}
	pending := 0

	var localBytes int64
	for _, dir := range dirs {
		if ctx.Err() != nil {
			break
		}
		s, err := LoadSession(dir)
		if err != nil {
			u.Log.Printf("%s: %v", filepath.Base(dir), err)
			st.Errors++
			continue
		}
		if s == nil {
			continue
		}

		if _, done := s.sessionMarker(); !done && u.Cfg.ServerURL != "" {
			finished := false
			if online {
				finished, err = u.uploadSession(ctx, s)
				if err != nil {
					u.Log.Printf("session %s: %v", s.ID, err)
					st.Errors++
					failed = true
					u.fail(err)
					if _, refused := refusal(err); refused {
						online = false // the others would be refused as well
					}
				}
			}
			if !finished {
				st.UploadPending = true
				pending++
			}
		}

		if u.applyRetention(s) {
			st.RetentionPending = true
		}
		localBytes += u.localBytes(s)
	}

	quota := int64(u.Cfg.DiskQuotaGB) << 30
	if quota > 0 && localBytes > quota && u.Now().Sub(u.quotaWarned) > 10*time.Minute {
		u.quotaWarned = u.Now()
		u.Log.Printf("WARNING: recorded sessions use %.1f GB locally, above the %d GB quota; nothing is deleted before it is uploaded",
			float64(localBytes)/(1<<30), u.Cfg.DiskQuotaGB)
	}
	if !u.lastUpload.IsZero() {
		u.state.LastUploadUnix = u.lastUpload.Unix()
	}
	u.writeStatus(pending, failed)
	return st
}

func digest(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}

// uploadSession sends whatever is ready. It reports finished == true once
// the whole session has been completed on the server.
func (u *Uploader) uploadSession(ctx context.Context, s *Session) (finished bool, err error) {
	if d := digest(s.Meta); u.metaSent[s.ID] != d {
		if err := u.Client.PutMeta(ctx, s.ID, s.Meta); err != nil {
			return false, fmt.Errorf("meta: %w", err)
		}
		u.metaSent[s.ID] = d
	}

	allUploaded := true
	var uploaded []int
	for _, seg := range s.Segments {
		if _, ok := s.segmentMarker(seg); ok {
			uploaded = append(uploaded, seg.Index)
			continue
		}
		video := s.videoPath(seg)
		videoMissing := !exists(video)
		if !videoMissing && !u.FileClosed(video) {
			// OBS is still finalising this file; later segments are not
			// ready either.
			allUploaded = false
			break
		}
		if err := u.uploadSegment(ctx, s, seg, videoMissing); err != nil {
			return false, fmt.Errorf("segment %d: %w", seg.Index, err)
		}
		uploaded = append(uploaded, seg.Index)
	}
	if !allUploaded {
		return false, nil
	}

	var manifest struct {
		SegmentCount int `json:"segment_count"`
	}
	switch {
	case s.Manifest != nil:
		if err := json.Unmarshal(s.Manifest, &manifest); err != nil {
			return false, fmt.Errorf("manifest.json: %w", err)
		}
		if manifest.SegmentCount != len(s.Segments) {
			return false, nil // segment files appeared after we listed them
		}
		return u.completeSession(ctx, s, uploaded, false)
	case !u.sessionAlive(s):
		// OBS died mid-recording: what was closed is uploaded, the
		// unfinished tail stays on disk.
		return u.completeSession(ctx, s, uploaded, true)
	default:
		return false, nil // still recording
	}
}

func (u *Uploader) sessionAlive(s *Session) bool {
	if s.ObsPID == 0 || !u.ProcessAlive(s.ObsPID) {
		return false
	}
	var newest time.Time
	entries, _ := os.ReadDir(s.Dir)
	for _, e := range entries {
		if info, err := e.Info(); err == nil && info.ModTime().After(newest) {
			newest = info.ModTime()
		}
	}
	return u.Now().Sub(newest) < staleSessionAge
}

func (u *Uploader) uploadSegment(ctx context.Context, s *Session, seg *SegmentInfo, videoMissing bool) error {
	files := map[string]string{
		"frames": s.framesPath(seg),
		"events": s.eventsPath(seg),
	}
	if videoMissing {
		u.Log.Printf("session %s segment %d: video file %s is gone; uploading the logs only", s.ID, seg.Index, seg.VideoPath)
	} else {
		files["video"] = s.videoPath(seg)
	}

	body := segmentComplete{Segment: seg.raw, Files: map[string]fileDigest{}}
	for _, kind := range []string{"frames", "events", "video"} {
		path, ok := files[kind]
		if !ok {
			continue
		}
		size, sum, err := u.Client.UploadFile(ctx, s.ID, seg.Index, kind, path)
		if err != nil {
			return fmt.Errorf("%s: %w", kind, err)
		}
		body.Files[kind] = fileDigest{Size: size, SHA256: sum}
	}

	mismatch, err := u.Client.CompleteSegment(ctx, s.ID, seg.Index, body)
	if err != nil {
		return err
	}
	if len(mismatch) > 0 {
		for _, kind := range mismatch {
			if err := u.Client.deleteFile(ctx, s.ID, seg.Index, kind); err != nil {
				return err
			}
		}
		return fmt.Errorf("server reported corrupted upload of %s; will resend", strings.Join(mismatch, ", "))
	}

	marker := segmentMarker{UploadedAt: unixNow(u.Now()), VideoMissing: videoMissing}
	if err := writeJSONFile(s.markerPath(seg), marker); err != nil {
		return err
	}
	u.lastUpload = u.Now()
	u.Log.Printf("session %s segment %d uploaded", s.ID, seg.Index)
	return nil
}

func (u *Uploader) completeSession(ctx context.Context, s *Session, uploaded []int, aborted bool) (bool, error) {
	if uploaded == nil {
		uploaded = []int{}
	}
	body := sessionComplete{Manifest: s.Manifest, Aborted: aborted, Segments: uploaded}
	if body.Manifest == nil {
		body.Manifest = json.RawMessage("null")
	}
	if err := u.Client.CompleteSession(ctx, s.ID, body); err != nil {
		return false, err
	}
	marker := sessionMarker{CompletedAt: unixNow(u.Now()), Aborted: aborted}
	if err := writeJSONFile(filepath.Join(s.Dir, sessionDoneFile), marker); err != nil {
		return false, err
	}
	delete(u.metaSent, s.ID)
	if aborted {
		u.Log.Printf("session %s completed as aborted (%d segments)", s.ID, len(uploaded))
	} else {
		u.Log.Printf("session %s completed (%d segments)", s.ID, len(uploaded))
	}
	return true, nil
}

func removeIfExists(path string) error {
	err := os.Remove(path)
	if err == nil || errors.Is(err, os.ErrNotExist) {
		return nil
	}
	return err
}

// applyRetention deletes the local copies of uploaded segments once they
// are old enough, and finally the session directory itself. Only files the
// server has confirmed are ever deleted. It reports whether deletions are
// still outstanding.
func (u *Uploader) applyRetention(s *Session) (pending bool) {
	now := u.Now()
	allGone := true
	for _, seg := range s.Segments {
		m, ok := s.segmentMarker(seg)
		if !ok {
			allGone = false
			continue
		}
		if now.Sub(time.Unix(m.UploadedAt, 0)) < u.Cfg.Retention() {
			allGone = false
			pending = true
			continue
		}
		for _, path := range []string{s.videoPath(seg), s.framesPath(seg), s.eventsPath(seg)} {
			if err := removeIfExists(path); err != nil {
				u.Log.Printf("session %s: cannot delete %s: %v", s.ID, path, err)
				allGone = false
				pending = true
			}
		}
	}

	if _, done := s.sessionMarker(); !done || !allGone {
		return pending
	}
	// A crashed recording leaves an unfinished tail segment that was never
	// uploaded; keep the directory so it can be recovered by hand.
	for _, pattern := range []string{"seg_*.frames", "seg_*.events"} {
		if left, _ := filepath.Glob(filepath.Join(s.Dir, pattern)); len(left) > 0 {
			return pending
		}
	}
	if err := os.RemoveAll(s.Dir); err != nil {
		u.Log.Printf("session %s: cannot remove directory: %v", s.ID, err)
		return true
	}
	u.Log.Printf("session %s: local files removed", s.ID)
	return pending
}

// localBytes is the disk space a session still occupies, videos included.
func (u *Uploader) localBytes(s *Session) int64 {
	var total int64
	for _, seg := range s.Segments {
		for _, path := range []string{s.videoPath(seg), s.framesPath(seg), s.eventsPath(seg)} {
			if info, err := os.Stat(path); err == nil {
				total += info.Size()
			}
		}
	}
	return total
}
