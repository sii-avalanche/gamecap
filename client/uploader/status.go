package main

import (
	"context"
	"errors"
	"net/http"
	"path/filepath"
	"time"
)

// The file the recorder's settings window reads to tell the user how
// uploading is going: uploader_status.json in the data directory.
const statusFileName = "uploader_status.json"

// How long an unchanged status may stay in the file before it is written
// again, so that a reader can tell a running uploader from one that is gone.
const statusHeartbeat = time.Minute

const (
	stateNoServer    = "no_server"   // no server address is set; everything stays local
	stateOK          = "ok"          // the server takes our uploads
	stateRejected    = "rejected"    // the server refuses our token or nickname; Code says why
	stateUnreachable = "unreachable" // no answer from the server
	stateError       = "error"       // the server answers, but something went wrong
)

// uploadState is what the status file holds.
type uploadState struct {
	UpdatedUnix    int64  `json:"updated_unix"`
	State          string `json:"state"`
	Code           string `json:"code,omitempty"`    // the server's reason for a refusal, e.g. "token_unknown"
	Message        string `json:"message,omitempty"` // the error as text, for a log or a tooltip
	Nickname       string `json:"nickname,omitempty"`
	TokensRequired bool   `json:"tokens_required"`
	Pending        int    `json:"pending_sessions"` // sessions with something left to send
	LastUploadUnix int64  `json:"last_upload_unix,omitempty"`
	ServerURL      string `json:"server_url"`
	SettingsStamp  int64  `json:"settings_stamp"` // of the settings this pass ran with
	UpdateState    string `json:"update_state,omitempty"`
	UpdateVersion  string `json:"update_version,omitempty"`
}

// refusal returns the server's reason when err says that our token or
// nickname is not accepted.
func refusal(err error) (code string, ok bool) {
	var he *httpError
	if !errors.As(err, &he) {
		return "", false
	}
	if he.Status != http.StatusUnauthorized && he.Status != http.StatusForbidden {
		return "", false
	}
	if code = he.Code(); code == "" {
		code = "refused"
	}
	return code, true
}

// greet asks the server whether it takes our uploads. It reports false when
// there is no point in trying to upload in this pass.
func (u *Uploader) greet(ctx context.Context) bool {
	if u.greeted {
		return true
	}
	reply, err := u.Client.Hello(ctx)
	var he *httpError
	switch {
	case err == nil:
		u.greeted = true
		u.state.TokensRequired = reply.TokensRequired
		u.state.Nickname = reply.Contributor.Nickname
		if reply.TokensRequired {
			u.Log.Printf("the server accepts the token; uploads show as %q", reply.Contributor.Nickname)
		}
		return true
	case errors.As(err, &he):
		if _, refused := refusal(err); refused {
			u.fail(err)
			return false
		}
		// A server from before tokens does not know the question, and one
		// in trouble may still take files: go on and see.
		u.greeted = he.Status == http.StatusNotFound || he.Status == http.StatusMethodNotAllowed
		u.state.TokensRequired = false
		u.state.Nickname = ""
		return true
	default:
		u.fail(err)
		return false
	}
}

// fail remembers why this pass did not get through.
func (u *Uploader) fail(err error) {
	msg := err.Error()
	if msg != u.lastFailure {
		u.Log.Printf("uploading is held up: %v", err)
		u.lastFailure = msg
	}
	u.state.Message = msg
	var he *httpError
	if code, refused := refusal(err); refused {
		u.state.State, u.state.Code = stateRejected, code
		u.greeted = false // ask again: the token may be put right on either side
	} else if errors.As(err, &he) {
		u.state.State, u.state.Code = stateError, ""
	} else {
		u.state.State, u.state.Code = stateUnreachable, ""
	}
}

// writeStatus puts the outcome of a pass into the status file, when it
// differs from what is there or what is there is getting old.
func (u *Uploader) writeStatus(pending int, failed bool) {
	st := &u.state
	switch {
	case u.Cfg.ServerURL == "":
		*st = uploadState{State: stateNoServer}
	case !failed:
		st.State, st.Code, st.Message = stateOK, "", ""
		u.lastFailure = ""
	}
	st.ServerURL = u.Cfg.ServerURL
	st.SettingsStamp = u.Cfg.SettingsStamp
	st.Pending = pending
	if u.UpdateStatus != nil {
		us := u.UpdateStatus()
		st.UpdateState = us.State
		st.UpdateVersion = us.Version
	}
	now := u.Now()
	same := u.written
	same.UpdatedUnix = st.UpdatedUnix
	if same == *st && now.Sub(time.Unix(u.written.UpdatedUnix, 0)) < statusHeartbeat {
		return
	}
	st.UpdatedUnix = now.Unix()
	if err := writeJSONFile(filepath.Join(u.Cfg.DataDir, statusFileName), st); err == nil {
		u.written = *st
	}
}
