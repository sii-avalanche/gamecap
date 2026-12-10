package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"strconv"
	"time"
)

func userAgent() string {
	return "gamecap-uploader/" + version
}

// Client speaks the upload protocol described in docs/upload-protocol.md.
type Client struct {
	Base      string // server_url, no trailing slash
	ClientID  string
	Token     string // sent as "Authorization: Bearer"; empty for a server without tokens
	Nickname  string
	HTTP      *http.Client
	ChunkSize int64
}

func NewClient(base, clientID string) *Client {
	return &Client{
		Base:      base,
		ClientID:  clientID,
		HTTP:      &http.Client{Timeout: 10 * time.Minute},
		ChunkSize: 8 << 20,
	}
}

type httpError struct {
	Status int
	Body   string
}

func (e *httpError) Error() string {
	return fmt.Sprintf("server returned %d: %s", e.Status, e.Body)
}

// Code is the short reason a server gives with some refusals, such as
// "token_unknown".
func (e *httpError) Code() string {
	var body struct {
		Code string `json:"code"`
	}
	json.Unmarshal([]byte(e.Body), &body)
	return body.Code
}

func (c *Client) url(parts ...string) string {
	u := c.Base + "/api/v1"
	for _, p := range parts {
		u += "/" + url.PathEscape(p)
	}
	return u
}

func (c *Client) do(ctx context.Context, method, u string, body io.Reader, contentType string, out any) error {
	req, err := http.NewRequestWithContext(ctx, method, u, body)
	if err != nil {
		return err
	}
	// Send file chunks with an explicit length rather than chunked transfer
	// encoding, which not every server or proxy accepts for uploads.
	if sr, ok := body.(*io.SectionReader); ok {
		req.ContentLength = sr.Size()
	}
	req.Header.Set("User-Agent", userAgent())
	req.Header.Set("X-Gamecap-Client", c.ClientID)
	if c.Token != "" {
		req.Header.Set("Authorization", "Bearer "+c.Token)
	}
	if c.Nickname != "" {
		// Header values are ASCII; the server undoes the escaping.
		req.Header.Set("X-Gamecap-Nickname", url.PathEscape(c.Nickname))
	}
	if contentType != "" {
		req.Header.Set("Content-Type", contentType)
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	data, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode < 200 || resp.StatusCode > 299 {
		return &httpError{Status: resp.StatusCode, Body: string(bytes.TrimSpace(data))}
	}
	if out != nil && len(data) > 0 {
		return json.Unmarshal(data, out)
	}
	return nil
}

type helloReply struct {
	TokensRequired bool `json:"tokens_required"`
	Contributor    struct {
		ID       string `json:"id"`
		Nickname string `json:"nickname"`
	} `json:"contributor"`
}

// Hello asks the server whether it takes uploads from us, before there is
// anything to send, and tells it our nickname.
func (c *Client) Hello(ctx context.Context) (helloReply, error) {
	var reply helloReply
	ctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	err := c.do(ctx, http.MethodPost, c.url("hello"), nil, "", &reply)
	return reply, err
}

func (c *Client) PutMeta(ctx context.Context, sid string, meta []byte) error {
	return c.do(ctx, http.MethodPut, c.url("sessions", sid, "meta"), bytes.NewReader(meta), "application/json", nil)
}

type fileStatus struct {
	Size int64 `json:"size"`
}

func (c *Client) fileURL(sid string, seg int, kind string) string {
	return c.url("sessions", sid, "segments", strconv.Itoa(seg), "files", kind)
}

// remoteSize asks how many bytes of a file the server already holds.
func (c *Client) remoteSize(ctx context.Context, sid string, seg int, kind string) (int64, error) {
	var st fileStatus
	err := c.do(ctx, http.MethodGet, c.fileURL(sid, seg, kind), nil, "", &st)
	if he, ok := err.(*httpError); ok && he.Status == http.StatusNotFound {
		return 0, nil
	}
	return st.Size, err
}

func (c *Client) deleteFile(ctx context.Context, sid string, seg int, kind string) error {
	err := c.do(ctx, http.MethodDelete, c.fileURL(sid, seg, kind), nil, "", nil)
	if he, ok := err.(*httpError); ok && he.Status == http.StatusNotFound {
		return nil
	}
	return err
}

// UploadFile sends a local file in chunks, continuing from whatever the
// server already has. It returns the file's size and SHA-256.
func (c *Client) UploadFile(ctx context.Context, sid string, seg int, kind, path string) (int64, string, error) {
	f, err := os.Open(path)
	if err != nil {
		return 0, "", err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return 0, "", err
	}
	size := info.Size()

	offset, err := c.remoteSize(ctx, sid, seg, kind)
	if err != nil {
		return 0, "", err
	}
	if offset > size {
		// The server holds something else under this name; start over.
		if err := c.deleteFile(ctx, sid, seg, kind); err != nil {
			return 0, "", err
		}
		offset = 0
	}

	conflicts := 0
	for offset < size {
		n := c.ChunkSize
		if size-offset < n {
			n = size - offset
		}
		chunk := io.NewSectionReader(f, offset, n)
		u := c.fileURL(sid, seg, kind) + "?offset=" + strconv.FormatInt(offset, 10)
		var st fileStatus
		err := c.do(ctx, http.MethodPut, u, chunk, "application/octet-stream", &st)
		if he, ok := err.(*httpError); ok && he.Status == http.StatusConflict {
			// Someone else moved the offset (e.g. a retried request that
			// did land). Ask where the server is and continue from there.
			conflicts++
			if conflicts > 5 {
				return 0, "", fmt.Errorf("%s: offset keeps conflicting", kind)
			}
			if offset, err = c.remoteSize(ctx, sid, seg, kind); err != nil {
				return 0, "", err
			}
			if offset > size {
				if err := c.deleteFile(ctx, sid, seg, kind); err != nil {
					return 0, "", err
				}
				offset = 0
			}
			continue
		}
		if err != nil {
			return 0, "", err
		}
		offset += n
	}

	sum, err := sha256File(path)
	if err != nil {
		return 0, "", err
	}
	return size, sum, nil
}

func sha256File(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

type fileDigest struct {
	Size   int64  `json:"size"`
	SHA256 string `json:"sha256"`
}

type segmentComplete struct {
	Segment json.RawMessage       `json:"segment"`
	Files   map[string]fileDigest `json:"files"`
}

type completeError struct {
	Mismatch []string `json:"mismatch"`
}

// CompleteSegment asks the server to verify and seal a segment. When the
// server reports files that do not match their digest, their names are
// returned so they can be sent again.
func (c *Client) CompleteSegment(ctx context.Context, sid string, seg int, body segmentComplete) ([]string, error) {
	raw, err := json.Marshal(body)
	if err != nil {
		return nil, err
	}
	u := c.url("sessions", sid, "segments", strconv.Itoa(seg), "complete")
	err = c.do(ctx, http.MethodPost, u, bytes.NewReader(raw), "application/json", nil)
	if he, ok := err.(*httpError); ok && he.Status == http.StatusUnprocessableEntity {
		var ce completeError
		if json.Unmarshal([]byte(he.Body), &ce) == nil && len(ce.Mismatch) > 0 {
			return ce.Mismatch, nil
		}
	}
	return nil, err
}

type sessionComplete struct {
	Manifest json.RawMessage `json:"manifest"` // null when the recording ended abnormally
	Aborted  bool            `json:"aborted"`
	Segments []int           `json:"segments"` // indices that were uploaded
}

func (c *Client) CompleteSession(ctx context.Context, sid string, body sessionComplete) error {
	raw, err := json.Marshal(body)
	if err != nil {
		return err
	}
	return c.do(ctx, http.MethodPost, c.url("sessions", sid, "complete"), bytes.NewReader(raw), "application/json", nil)
}
