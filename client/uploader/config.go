package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// Config mirrors the keys of the plugin's config.json. Unknown keys are
// ignored; the plugin owns the file and writes the defaults.
type Config struct {
	ServerURL        string `json:"server_url"`
	DataDir          string `json:"data_dir"`
	RetentionMinutes int    `json:"retention_minutes"`
	DiskQuotaGB      int    `json:"disk_quota_gb"`
	ClientID         string `json:"client_id"`
	// Who is uploading: the token the server's operator handed out, and
	// the name the uploads show under.
	Token    string `json:"token"`
	Nickname string `json:"nickname"`
	// Changed by the plugin whenever it saves the settings. It is copied
	// into the status file, so the settings window can tell a status that
	// belongs to what it has just saved from an older one.
	SettingsStamp int64 `json:"settings_stamp"`
	// nil when absent from config.json, which defaults to enabled.
	AutoUpdate *bool `json:"auto_update,omitempty"`
}

func (c Config) AutoUpdateEnabled() bool {
	return c.AutoUpdate == nil || *c.AutoUpdate
}

func (c Config) Retention() time.Duration {
	return time.Duration(c.RetentionMinutes) * time.Minute
}

func (c Config) SessionsDir() string {
	return filepath.Join(c.DataDir, "sessions")
}

// LoadConfig reads the plugin's config file. An empty data_dir means "next
// to the config file", the same default the plugin uses.
func LoadConfig(path string) (Config, error) {
	cfg := Config{RetentionMinutes: 10, DiskQuotaGB: 50}
	raw, err := os.ReadFile(path)
	if err != nil {
		return cfg, err
	}
	if err := json.Unmarshal(raw, &cfg); err != nil {
		return cfg, err
	}
	cfg.ServerURL = strings.TrimRight(strings.TrimSpace(cfg.ServerURL), "/")
	cfg.Token = strings.TrimSpace(cfg.Token)
	cfg.Nickname = strings.TrimSpace(cfg.Nickname)
	if cfg.DataDir == "" {
		cfg.DataDir = filepath.Dir(path)
	}
	cfg.DataDir = filepath.FromSlash(cfg.DataDir)
	if cfg.RetentionMinutes < 0 {
		cfg.RetentionMinutes = 0
	}
	return cfg, nil
}
