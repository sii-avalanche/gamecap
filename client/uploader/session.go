package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

// Files the uploader adds to a session directory to remember its progress.
const (
	sessionDoneFile = "session.uploaded"
	uploadedSuffix  = ".uploaded"
)

// SegmentInfo is the subset of seg_NNNNN.json the uploader needs.
type SegmentInfo struct {
	Index      int    `json:"index"`
	VideoPath  string `json:"video_path"`
	VideoFile  string `json:"video_file"`
	FramesFile string `json:"frames_file"`
	EventsFile string `json:"events_file"`
	Final      bool   `json:"final"`

	raw      json.RawMessage
	jsonPath string
}

type segmentMarker struct {
	UploadedAt   int64 `json:"uploaded_at"` // unix seconds
	VideoMissing bool  `json:"video_missing,omitempty"`
}

type sessionMarker struct {
	CompletedAt int64 `json:"completed_at"`
	Aborted     bool  `json:"aborted"`
}

// Session is one recording's directory on disk.
type Session struct {
	ID       string
	Dir      string
	Meta     json.RawMessage
	ObsPID   int
	Segments []*SegmentInfo
	Manifest json.RawMessage // nil while the recording is still running
}

func (s *Session) markerPath(seg *SegmentInfo) string {
	return strings.TrimSuffix(seg.jsonPath, ".json") + uploadedSuffix
}

func (s *Session) framesPath(seg *SegmentInfo) string {
	return filepath.Join(s.Dir, filepath.Base(seg.FramesFile))
}

func (s *Session) eventsPath(seg *SegmentInfo) string {
	return filepath.Join(s.Dir, filepath.Base(seg.EventsFile))
}

func (s *Session) videoPath(seg *SegmentInfo) string {
	return filepath.FromSlash(seg.VideoPath)
}

func readJSONFile(path string, v any) error {
	raw, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	return json.Unmarshal(raw, v)
}

func writeJSONFile(path string, v any) error {
	raw, err := json.Marshal(v)
	if err != nil {
		return err
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, raw, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

func exists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

// LoadSession reads a session directory. It returns (nil, nil) for a
// directory that is not (yet) a session.
func LoadSession(dir string) (*Session, error) {
	metaRaw, err := os.ReadFile(filepath.Join(dir, "meta.json"))
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var meta struct {
		SessionID string `json:"session_id"`
		ObsPID    int    `json:"obs_pid"`
	}
	if err := json.Unmarshal(metaRaw, &meta); err != nil {
		return nil, fmt.Errorf("meta.json: %w", err)
	}
	s := &Session{ID: meta.SessionID, Dir: dir, Meta: metaRaw, ObsPID: meta.ObsPID}
	if s.ID == "" {
		s.ID = filepath.Base(dir)
	}

	paths, _ := filepath.Glob(filepath.Join(dir, "seg_*.json"))
	for _, p := range paths {
		raw, err := os.ReadFile(p)
		if err != nil {
			return nil, err
		}
		seg := &SegmentInfo{raw: raw, jsonPath: p}
		if err := json.Unmarshal(raw, seg); err != nil {
			return nil, fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
		s.Segments = append(s.Segments, seg)
	}
	sort.Slice(s.Segments, func(i, j int) bool { return s.Segments[i].Index < s.Segments[j].Index })

	if raw, err := os.ReadFile(filepath.Join(dir, "manifest.json")); err == nil {
		s.Manifest = raw
	}
	return s, nil
}

func (s *Session) segmentMarker(seg *SegmentInfo) (segmentMarker, bool) {
	var m segmentMarker
	if err := readJSONFile(s.markerPath(seg), &m); err != nil {
		return m, false
	}
	return m, true
}

func (s *Session) sessionMarker() (sessionMarker, bool) {
	var m sessionMarker
	if err := readJSONFile(filepath.Join(s.Dir, sessionDoneFile), &m); err != nil {
		return m, false
	}
	return m, true
}

// ListSessions returns the session directories under root, oldest first
// (session ids start with a timestamp).
func ListSessions(root string) ([]string, error) {
	entries, err := os.ReadDir(root)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var dirs []string
	for _, e := range entries {
		if e.IsDir() {
			dirs = append(dirs, filepath.Join(root, e.Name()))
		}
	}
	sort.Strings(dirs)
	return dirs, nil
}

func unixNow(now time.Time) int64 { return now.Unix() }
