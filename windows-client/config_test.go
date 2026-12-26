// SPDX-License-Identifier: GPL-2.0-or-later
package main

import (
	"strings"
	"testing"
)

func TestSplitHostPort(t *testing.T) {
	cases := []struct{ in, host, port, clean string }{
		{"192.168.1.10:3391", "192.168.1.10", "3391", "192.168.1.10:3391"},
		{"192.168.1.20", "192.168.1.20", "3389", "192.168.1.20"},
		{"my-host.local:3395", "my-host.local", "3395", "my-host.local:3395"},
		{"[::1]:3391", "::1", "3391", "[::1]:3391"},
		{"[::1]", "::1", "3389", "[::1]:3389"},
		{"::1", "::1", "3389", "[::1]:3389"},
		{"  192.168.1.10:3391  ", "192.168.1.10", "3391", "192.168.1.10:3391"},
		{"192.168.1.10:99999", "", "", ""},
		{"192.168.1.10\r\nfoo:bar", "", "", ""},
		{"192.168.1.10\x00:3389", "", "", ""},
		{"", "", "", ""},
	}
	for _, tc := range cases {
		h, p, c := splitHostPort(tc.in)
		if h != tc.host || p != tc.port || c != tc.clean {
			t.Fatalf("splitHostPort(%q) = (%q,%q,%q), want (%q,%q,%q)", tc.in, h, p, c, tc.host, tc.port, tc.clean)
		}
	}
}

func TestBuildRDP(t *testing.T) {
	cfg := defaultConfig()
	cfg.Username = "tester"
	out := buildRDP(cfg, "192.168.1.20:3395")
	for _, want := range []string{
		"use multimon:i:1\r\n",
		"videoplaybackmode:i:1\r\n",
		"connection type:i:6\r\n",
		"full address:s:192.168.1.20:3395\r\n",
		"username:s:tester\r\n",
		"dynamic resolution:i:1\r\n",
		"redirectclipboard:i:1\r\n",
		"audiomode:i:0\r\n",
		"authentication level:i:2\r\n",
	} {
		if !strings.Contains(out, want) {
			t.Fatalf("missing %q in RDP output:\n%s", want, out)
		}
	}
}

func TestBuildRDPOptions(t *testing.T) {
	cfg := defaultConfig()
	cfg.Audio = true
	out := buildRDP(cfg, "192.168.1.20:3395")
	for _, want := range []string{"screen mode id:i:2\r\n", "audiomode:i:0\r\n"} {
		if !strings.Contains(out, want) {
			t.Fatalf("missing %q in RDP output:\n%s", want, out)
		}
	}
	cfg.Fullscreen = false
	cfg.Audio = false
	out = buildRDP(cfg, "192.168.1.20:3395")
	for _, want := range []string{"screen mode id:i:1\r\n", "audiomode:i:2\r\n"} {
		if !strings.Contains(out, want) {
			t.Fatalf("missing %q in RDP output:\n%s", want, out)
		}
	}
}
