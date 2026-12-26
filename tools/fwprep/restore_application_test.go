// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/unix"
)

func TestPreviewAppLink(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "Current")
	for _, bad := range []string{"", "/System", "../outside", "A/../../outside", "bad\x00path"} {
		if appLink(root, path, bad) == nil {
			t.Fatal(bad)
		}
	}
	if err := appLink(root, path, "A"); err != nil {
		t.Fatal(err)
	}
	var buf [32]byte
	n, err := unix.Lgetxattr(path, appLinkAttr, buf[:])
	if err != nil || string(buf[:n]) != "A" || appLink(root, path, "B") == nil {
		t.Fatal("expected a private, non-replaceable guest link", err)
	}
}

func makeFakeDMGWithKoly(t *testing.T, path string, size int64) *os.File {
	t.Helper()
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Truncate(size); err != nil {
		f.Close()
		t.Fatal(err)
	}
	if _, err := f.WriteAt([]byte("koly"), size-512); err != nil {
		f.Close()
		t.Fatal(err)
	}
	return f
}

func TestPreviewApplication(t *testing.T) {
	files := t.TempDir()
	root := filepath.Join(files, "macos-full-import")
	apps := filepath.Join(root, macDataPath, "Applications")
	if err := os.MkdirAll(apps, 0755); err != nil {
		t.Fatal(err)
	}
	if _, err := appDestination(files); err == nil {
		t.Fatal("accepted an unfinished volume")
	}
	if err := os.WriteFile(filepath.Join(root, ".full-import-ready"), nil, 0600); err != nil {
		t.Fatal(err)
	}
	base, err := appDestination(files)
	if err != nil || base != apps {
		t.Fatal(base, err)
	}
	progress := func(phase string, done, total int64) {
		if done == 0 || done == total {
			t.Log(phase, done, total)
		}
	}
	no := func() bool { return false }

	// Empty file rejected immediately.
	bad, err := os.Create(filepath.Join(files, "bad.dmg"))
	if err != nil {
		t.Fatal(err)
	}
	defer bad.Close()
	if !errors.Is(installApplication(bad, files, progress, no), wrongAppImage) {
		t.Fatal("empty file accepted")
	}

	// Running desktop boot lock must block application installation.
	lock, err := os.OpenFile(filepath.Join(files, "macos-session/boot.lock"), os.O_RDWR, 0600)
	if err != nil {
		t.Fatal(err)
	}
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		t.Fatal(err)
	}
	if err := installApplication(bad, files, progress, no); err == nil || errors.Is(err, wrongAppImage) {
		t.Fatal("did not respect the desktop boot lock")
	}
	lock.Close()

	// Non-DMG random file rejected quickly.
	if err := bad.Truncate(4096); err != nil {
		t.Fatal(err)
	}
	if !errors.Is(installApplication(bad, files, progress, no), wrongAppImage) {
		t.Fatal("non-DMG file accepted")
	}

	// Fake file with koly trailer honors cancellation and cleans up work dir.
	fake := makeFakeDMGWithKoly(t, filepath.Join(files, "fake.dmg"), 1<<20)
	defer fake.Close()
	if !errors.Is(installApplication(fake, files, progress, func() bool { return true }), restoreCancelled) {
		t.Fatal("cancellation ignored")
	}
	if _, err := os.Lstat(filepath.Join(files, ".mine-application-work")); !os.IsNotExist(err) {
		t.Fatal("work tree retained")
	}

	// Corrupt koly DMG must be rejected cleanly.
	if err := installApplication(fake, files, progress, no); err == nil {
		t.Fatal("corrupt koly DMG accepted")
	}

	// Optional truncated DMG fixture test.
	if path := os.Getenv("MINE_TRUNCATED_DMG"); path != "" {
		f, err := os.Open(path)
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		if err := installApplication(f, files, progress, no); err == nil {
			t.Fatal("truncated DMG accepted")
		}
	}

	// Optional generic DMG fixture test (HFS+ and/or APFS).
	if raw := os.Getenv("MINE_TEST_DMGS"); raw != "" {
		for _, dmgPath := range strings.Split(raw, ",") {
			dmgPath = strings.TrimSpace(dmgPath)
			if dmgPath == "" {
				continue
			}
			t.Run(filepath.Base(dmgPath), func(t *testing.T) {
				tmpFiles := t.TempDir()
				tmpRoot := filepath.Join(tmpFiles, "macos-full-import")
				tmpApps := filepath.Join(tmpRoot, macDataPath, "Applications")
				if err := os.MkdirAll(tmpApps, 0755); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(filepath.Join(tmpRoot, ".full-import-ready"), nil, 0600); err != nil {
					t.Fatal(err)
				}
				f, err := os.Open(dmgPath)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()
				if err := installApplication(f, tmpFiles, progress, no); err != nil {
					t.Fatalf("install %s: %v", dmgPath, err)
				}
				entries, err := os.ReadDir(tmpApps)
				if err != nil || len(entries) != 1 || !strings.HasSuffix(entries[0].Name(), ".app") {
					t.Fatalf("unexpected installed apps: %v %v", entries, err)
				}
				appPath := filepath.Join(tmpApps, entries[0].Name())
				if err := validateApplication(appPath); err != nil {
					t.Fatalf("installed app invalid: %v", err)
				}
				// Re-installing over an existing app must preserve the existing app.
				if err := installApplication(f, tmpFiles, progress, no); err == nil {
					t.Fatal("overwrote an existing installation")
				}
				t.Logf("installed %s from %s", entries[0].Name(), filepath.Base(dmgPath))
			})
		}
	}

	// Optional WeChat universal APFS DMG test (installed through the exact same generic flow).
	if path := os.Getenv("MINE_WECHAT_DMG"); path != "" {
		dest := filepath.Join(apps, "WeChat.app")
		f, err := os.Open(path)
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		if err := os.Symlink("dangling", dest); err != nil {
			t.Fatal(err)
		}
		if err := installApplication(f, files, progress, no); err == nil {
			t.Fatal("accepted an occupied destination")
		}
		if link, err := os.Readlink(dest); err != nil || link != "dangling" {
			t.Fatal("changed an existing link", err)
		}
		if err := os.Remove(dest); err != nil {
			t.Fatal(err)
		}
		if err := installApplication(f, files, progress, no); err != nil {
			t.Fatal(err)
		}
		count, links, exec := 0, 0, 0
		err = filepath.Walk(dest, func(p string, st os.FileInfo, err error) error {
			if err == nil && !st.IsDir() {
				count++
				if st.Mode()&0111 != 0 {
					exec++
				}
				if n, _ := unix.Lgetxattr(p, appLinkAttr, nil); n > 0 {
					links++
				}
			}
			return err
		})
		if err != nil || count != 586 || links != 133 || exec != 88 {
			t.Fatal(count, links, exec, err)
		}
		skia := filepath.Join(dest, "Contents/MacOS/WeChatAppEx.app/Contents/Frameworks",
			"WeChatAppEx Framework.framework/Versions/C/Libraries/xfile/libxfile_skia.dylib")
		var target [256]byte
		n, err := unix.Lgetxattr(skia, appLinkAttr, target[:])
		if err != nil || string(target[:n]) != "../xeditor/libxeditor_app.dylib" {
			t.Fatal("missing nested relative link", err)
		}
		if err := installApplication(f, files, progress, no); err == nil {
			t.Fatal("overwrote an existing installation")
		}
		t.Log("files, links, executable files", count, links, exec)
		for _, name := range []string{"WeChatAppEx Helper (GPU)", "WeChatAppEx Helper"} {
			path := filepath.Join(dest, "Contents/MacOS/WeChatAppEx.app/Contents/Frameworks",
				"WeChatAppEx Framework.framework/Versions/C/Helpers", name+".app/Contents/MacOS", name)
			st, err := os.Lstat(path)
			if err != nil || !st.Mode().IsRegular() || st.Mode()&0111 == 0 || st.Size() == 0 {
				t.Fatal("missing embedded executable", name, err)
			}
		}
	}
}

func TestPreviewApplicationMetadata(t *testing.T) {
	dir := t.TempDir()
	macos := filepath.Join(dir, "Contents/MacOS")
	if err := os.MkdirAll(macos, 0755); err != nil {
		t.Fatal(err)
	}
	info := filepath.Join(dir, "Contents/Info.plist")
	set := func(executable any, kind string) {
		if err := writeDesktopPlist(info, desktopPlist{"CFBundleExecutable": executable, "CFBundlePackageType": kind}, 0600); err != nil {
			t.Fatal(err)
		}
	}
	for _, invalid := range []string{"", ".", "..", "dir/../tool", "../tool", "/bad", "a\x00b"} {
		if appLeaf(invalid) {
			t.Fatal("accepted invalid path", invalid)
		}
	}
	set("Demo Client", "APPL")
	if validateApplication(dir) == nil {
		t.Fatal("missing executable")
	}
	path := filepath.Join(macos, "Demo Client")
	if err := os.WriteFile(path, []byte("test"), 0600); err != nil || validateApplication(dir) == nil {
		t.Fatal("expected a non-executable file", err)
	}
	if err := os.Chmod(path, 0700); err != nil {
		t.Fatal(err)
	}
	if err := validateApplication(dir); err != nil {
		t.Fatal("a standard app without helpers should be accepted", err)
	}
	set("Demo Client", "BNDL")
	if validateApplication(dir) == nil {
		t.Fatal("not an application")
	}
	set(42, "APPL")
	if validateApplication(dir) == nil {
		t.Fatal("invalid executable")
	}
}
