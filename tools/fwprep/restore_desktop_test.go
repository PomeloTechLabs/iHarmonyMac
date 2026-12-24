// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"os"
	"path/filepath"
	"testing"
)

func TestPreviewHome(t *testing.T) {
	for _, auto := range []bool{false, true} {
		data := t.TempDir()
		check := func(err error) {
			t.Helper()
			if err != nil {
				t.Fatal(err)
			}
		}
		path := func(name string) string { return filepath.Join(data, name) }
		for _, dir := range []string{desktopRecord + "/users", desktopRecord + "/groups", "private/etc", "Library/Preferences", "Library/User Template/Non_localized", "Library/User Template/English.lproj"} {
			check(os.MkdirAll(path(dir), 0700))
		}
		check(writeDesktopPlist(path(desktopRecord+"/users/root.plist"), desktopPlist{"uid": []string{"0"}}, 0600))
		staff := path(desktopRecord + "/groups/staff.plist")
		check(writeDesktopPlist(staff, desktopPlist{"users": []string{"root"}}, 0600))
		var key [12]byte
		rand.Read(key[:])
		opts := desktopOptions{[]byte(hex.EncodeToString(key[:])), auto}
		check(createDesktopAccount(data, opts))
		check(seedDesktopHome(data))
		safari := path(desktopHome + "/Library/Preferences/com.apple.Safari.plist")
		blank, err := os.ReadFile(safari)
		check(err)
		expected := path("expected.plist")
		check(writeDesktopPlist(expected, desktopPlist{"NewTabBehavior": 1, "NewWindowBehavior": 1}, 0600))
		want, err := os.ReadFile(expected)
		check(err)
		if !bytes.Equal(blank, want) {
			t.Fatal("expected blank Safari windows and tabs")
		}
		check(writeDesktopPlist(safari, desktopPlist{"NewTabBehavior": 4, "custom": true}, 0600))
		before, err := os.ReadFile(safari)
		check(err)
		dock := path(desktopHome + "/Library/Preferences/com.apple.dock.plist")
		prefs, err := readDesktopPlist(dock, false)
		check(err)
		tiles := prefs["persistent-apps"].([]any)
		if len(tiles) != 6 {
			t.Fatalf("unexpected initial Dock size %d", len(tiles))
		}
		for i, app := range []string{"Apps", "Utilities/Terminal", "TextEdit", "Calculator", "Utilities/Activity%20Monitor", "System%20Settings"} {
			tile := tiles[i].(desktopPlist)
			file := tile["tile-data"].(desktopPlist)["file-data"].(desktopPlist)
			if file["_CFURLString"] != "file:///System/Applications/"+app+".app" {
				t.Fatalf("wrong initial Dock tile %d", i)
			}
		}
		check(writeDesktopPlist(dock, desktopPlist{"persistent-apps": []any{}, "orientation": "left"}, 0600))
		check(seedDesktopHome(data))
		after, err := os.ReadFile(safari)
		check(err)
		if !bytes.Equal(before, after) {
			t.Fatal("replaced existing Safari preferences")
		}
		prefs, err = readDesktopPlist(dock, false)
		check(err)
		if prefs["orientation"] != "left" || len(prefs["persistent-apps"].([]any)) != 0 {
			t.Fatal("replaced an existing Dock")
		}
		if err := createDesktopAccount(data, opts); err == nil {
			t.Fatal("replaced desktop")
		}
		users, err := readDesktopPlist(staff, false)
		check(err)
		if len(users["users"].([]any)) != 2 {
			t.Fatal("lost staff members")
		}
		user, err := os.ReadFile(path(desktopRecord + "/users/" + desktopLogin + ".plist"))
		check(err)
		if bytes.Contains(user, opts.password) {
			t.Fatal("account contains password")
		}
		login, err := readDesktopPlist(path("Library/Preferences/com.apple.loginwindow.plist"), false)
		check(err)
		_, err = os.Stat(path("private/etc/kcpassword"))
		if (err == nil) != auto || (login["autoLoginUser"] == desktopLogin) != auto {
			t.Fatal("login policy")
		}
	}
}

func TestPreviewRejectConflicts(t *testing.T) {
	if (desktopOptions{}).validate() == nil {
		t.Fatal("missing password accepted")
	}
	data := t.TempDir()
	name := filepath.Join(data, desktopRecord, "users", "root.plist")
	if err := os.MkdirAll(filepath.Dir(name), 0700); err != nil {
		t.Fatal(err)
	}
	if err := writeDesktopPlist(name, desktopPlist{"uid": []string{"501"}}, 0600); err != nil {
		t.Fatal(err)
	}
	if err := createDesktopAccount(data, desktopOptions{[]byte("rejected"), false}); err == nil || err.Error() != "用户模板中已有桌面账户" {
		t.Fatalf("UID collision: %v", err)
	}
}
