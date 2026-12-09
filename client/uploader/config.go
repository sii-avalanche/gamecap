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
	if cfg.DataDir == "" {
		cfg.DataDir = filepath.Dir(path)
	}
	cfg.DataDir = filepath.FromSlash(cfg.DataDir)
	if cfg.RetentionMinutes < 0 {
		cfg.RetentionMinutes = 0
	}
	return cfg, nil
}
