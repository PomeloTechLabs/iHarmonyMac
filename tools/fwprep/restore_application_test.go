// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"errors"
	"os"
	"path/filepath"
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
	dest := filepath.Join(apps, "WeChat.app")
	progress := func(phase string, done, total int64) {
		if done == 0 || done == total {
			t.Log(phase, done, total)
		}
	}
	no := func() bool { return false }
	bad, err := os.Create(filepath.Join(files, "bad.dmg"))
	if err != nil {
		t.Fatal(err)
	}
	defer bad.Close()
	if !errors.Is(installApplication(bad, files, progress, no), wrongAppImage) {
		t.Fatal("wrong image accepted")
	}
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
	if err := bad.Truncate(approvedDMGs[0].size); err != nil {
		t.Fatal(err)
	}
	if !errors.Is(installApplication(bad, files, progress, func() bool { return true }), restoreCancelled) {
		t.Fatal("cancellation ignored")
	}
	if _, err := os.Lstat(filepath.Join(files, ".mine-application-work")); !os.IsNotExist(err) {
		t.Fatal("work tree retained")
	}
	if path := os.Getenv("MINE_WECHAT_DMG"); path != "" {
		if !errors.Is(installApplication(bad, files, progress, no), wrongAppImage) {
			t.Fatal("accepted same-size, untrusted file")
		}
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
