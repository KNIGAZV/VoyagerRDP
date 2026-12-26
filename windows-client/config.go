// SPDX-License-Identifier: GPL-2.0-or-later
package main

import (
	"encoding/json"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

type Config struct {
	Address      string `json:"address"`
	Username     string `json:"username"`
	MultiMonitor bool   `json:"multimon"`
	Clipboard    bool   `json:"clipboard"`
	Audio        bool   `json:"audio"`
	RememberPass bool   `json:"remember_pass"`
	Fullscreen   bool   `json:"fullscreen"`
	DynamicRes   bool   `json:"dynamic_res"`
	AutoConnect  bool   `json:"auto_connect"`
}

func defaultConfig() Config {
	return Config{
		Address:      "",
		Username:     "",
		MultiMonitor: true,
		Clipboard:    true,
		Audio:        true,
		RememberPass: true,
		Fullscreen:   true,
		DynamicRes:   true,
		AutoConnect:  false,
	}
}

func hasControlChars(s string) bool {
	for i := 0; i < len(s); i++ {
		if s[i] < 0x20 || s[i] == 0x7f {
			return true
		}
	}
	return false
}

func isValidPort(p string) bool {
	if p == "" {
		return false
	}
	for i := 0; i < len(p); i++ {
		if p[i] < '0' || p[i] > '9' {
			return false
		}
	}
	n, err := strconv.Atoi(p)
	return err == nil && n >= 1 && n <= 65535
}

func configPath() string {
	base := os.Getenv("APPDATA")
	if base == "" {
		if dir, err := os.UserConfigDir(); err == nil && dir != "" {
			base = dir
		} else if home, herr := os.UserHomeDir(); herr == nil && home != "" {
			base = home
		} else {
			base = "."
		}
	}
	return filepath.Join(base, "VoyagerRDP", "config.json")
}

func loadConfig() Config {
	cfg := defaultConfig()
	data, err := os.ReadFile(configPath())
	if err != nil {
		return cfg
	}
	_ = json.Unmarshal(data, &cfg)
	return cfg
}

func saveConfig(cfg Config) error {
	p := configPath()
	if err := os.MkdirAll(filepath.Dir(p), 0o700); err != nil {
		return err
	}
	data, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil {
		return err
	}
	tmp := p + ".tmp"
	if err := os.WriteFile(tmp, data, 0o600); err != nil {
		return err
	}
	if err := os.Rename(tmp, p); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

func splitHostPort(addr string) (host string, port string, cleanAddr string) {
	a := strings.TrimSpace(addr)
	if a == "" || hasControlChars(a) {
		return "", "", ""
	}
	if h, p, err := net.SplitHostPort(a); err == nil {
		h = strings.TrimSpace(h)
		p = strings.TrimSpace(p)
		if h == "" || hasControlChars(h) || !isValidPort(p) {
			return "", "", ""
		}
		return h, p, net.JoinHostPort(h, p)
	}
	// Bare bracketed IPv6 literal, e.g. [::1]
	if strings.HasPrefix(a, "[") && strings.HasSuffix(a, "]") {
		h := strings.TrimSpace(a[1 : len(a)-1])
		if h == "" || hasControlChars(h) {
			return "", "", ""
		}
		return h, "3389", net.JoinHostPort(h, "3389")
	}
	// IPv6 literal without port or plain hostname/IPv4
	if strings.Contains(a, ":") && !strings.HasPrefix(a, "[") {
		return a, "3389", net.JoinHostPort(a, "3389")
	}
	if strings.ContainsAny(a, "[]") {
		return "", "", ""
	}
	return a, "3389", a
}

func buildRDP(cfg Config, addr string) string {
	b := func(v bool) int {
		if v {
			return 1
		}
		return 0
	}
	screenMode := 1
	if cfg.Fullscreen {
		screenMode = 2
	}
	audioMode := 2 // do not play
	if cfg.Audio {
		audioMode = 0 // bring to this computer
	}
	cleanAddr := strings.TrimSpace(addr)
	if hasControlChars(cleanAddr) {
		cleanAddr = ""
	}
	cleanUser := strings.TrimSpace(cfg.Username)
	if hasControlChars(cleanUser) {
		cleanUser = ""
	}
	lines := []string{
		fmt.Sprintf("screen mode id:i:%d", screenMode),
		fmt.Sprintf("use multimon:i:%d", b(cfg.MultiMonitor)),
		"span monitors:i:0",
		"desktopwidth:i:1920",
		"desktopheight:i:1080",
		"session bpp:i:32",
		"compression:i:1",
		"keyboardhook:i:2",
		"audiocapturemode:i:0",
		"videoplaybackmode:i:1",
		"connection type:i:6",
		"networkautodetect:i:1",
		"bandwidthautodetect:i:1",
		"displayconnectionbar:i:1",
		"enableworkspacereconnect:i:0",
		"disable wallpaper:i:0",
		"allow font smoothing:i:1",
		"allow desktop composition:i:1",
		"disable full window drag:i:0",
		"disable menu anims:i:0",
		"disable themes:i:0",
		"bitmapcachepersistenable:i:1",
		fmt.Sprintf("full address:s:%s", cleanAddr),
		fmt.Sprintf("username:s:%s", cleanUser),
		fmt.Sprintf("audiomode:i:%d", audioMode),
		fmt.Sprintf("redirectclipboard:i:%d", b(cfg.Clipboard)),
		"redirectprinters:i:0",
		"redirectcomports:i:0",
		"redirectsmartcards:i:0",
		"redirectposdevices:i:0",
		"autoreconnection enabled:i:1",
		"authentication level:i:2",
		"prompt for credentials:i:0",
		"negotiate security layer:i:1",
		"smart sizing:i:0",
		fmt.Sprintf("dynamic resolution:i:%d", b(cfg.DynamicRes)),
	}
	return strings.Join(lines, "\r\n") + "\r\n"
}
