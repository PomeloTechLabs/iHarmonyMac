// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"runtime/debug"
	"strings"
	"syscall"

	"github.com/blacktop/go-apfs/pkg/disk/dmg"
	"github.com/blacktop/go-apfs/types"
	"golang.org/x/sys/unix"
)

// Only parse a private copy of an approved distribution. The digest covers
// the entire disk including bundled helpers. Never run installer scripts.
type appDistribution struct {
	size   int64
	sha256 string
}

var approvedDMGs = [...]appDistribution{
	// Tencent Mac 4.2.1.98 (270690).
	{523594295, "fff298c92a460bb3cdc2a2695f04b1aeab7228167f51f47a3333c226252de92a"},
}

const appLinkAttr = "user.hsl.symlink-target.v1"

var wrongAppImage = errors.New("不支持此安装包，请使用页面提供的原始 DMG")

// Parse only a private snapshot, even when the picker returned a mutable file.
func snapshotAppImage(src, dst *os.File, progress restoreProgress, cancel func() bool) error {
	st, err := src.Stat()
	if err != nil || !st.Mode().IsRegular() || st.Size() <= 0 {
		return wrongAppImage
	}
	size := st.Size()
	known := false
	for _, entry := range approvedDMGs {
		if size == entry.size {
			known = true
			break
		}
	}
	if !known {
		return wrongAppImage
	}
	progress("appverify", 0, size)
	digest := sha256.New()
	reader := io.NewSectionReader(restoreInput{src, cancel}, 0, size)
	buf := make([]byte, 2<<20)
	for done := int64(0); done < size; {
		n, err := reader.Read(buf)
		if err != nil {
			return err
		}
		if _, err := dst.Write(buf[:n]); err != nil {
			return err
		}
		digest.Write(buf[:n])
		done += int64(n)
		if done%(32<<20) == 0 || done == size {
			progress("appverify", done, size)
		}
	}
	sum := hex.EncodeToString(digest.Sum(nil))
	for _, entry := range approvedDMGs {
		if size == entry.size && sum == entry.sha256 {
			return nil
		}
	}
	return wrongAppImage
}

// Guest symlinks are regular marker files. Never create a host symlink, or
// append to the system image's .hsl-links index on a live user volume.
func appLink(root, path, target string) error {
	rel, err := filepath.Rel(root, path)
	if err != nil || !filepath.IsLocal(rel) || rel == "." || target == "" ||
		filepath.IsAbs(target) || !filepath.IsLocal(filepath.Join(filepath.Dir(rel), target)) ||
		len(target) >= 4096 || strings.IndexByte(target, 0) >= 0 {
		return errors.New("应用内链接无效")
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	defer f.Close()
	return unix.Fsetxattr(int(f.Fd()), appLinkAttr, []byte(target), unix.XATTR_CREATE)
}

func appLeaf(name string) bool {
	return filepath.IsLocal(name) && name != "." && filepath.Base(name) == name &&
		!strings.ContainsAny(name, "/\x00\r\n")
}

// Resolve exactly one root application. The usual Applications alias and
// nested helpers are not installation targets.
func rootApplication(img *image) (string, error) {
	reader, err := img.reader()
	if err != nil {
		return "", err
	}
	entries, err := reader.ReadDirID(types.ROOT_DIR_INO_NUM)
	if err != nil {
		return "", err
	}
	var bundle string
	for _, ent := range entries {
		if ent.Type != uint16(types.DT_DIR) || !strings.HasSuffix(ent.Name, ".app") {
			continue
		}
		if bundle != "" || !appLeaf(ent.Name) || strings.HasPrefix(ent.Name, ".") {
			return "", wrongAppImage
		}
		bundle = ent.Name
	}
	if bundle == "" {
		return "", wrongAppImage
	}
	return bundle, nil
}

func validateApplication(dest string) error {
	contents := filepath.Join(dest, "Contents")
	meta, err := readDesktopPlist(filepath.Join(contents, "Info.plist"), false)
	if err != nil {
		return errors.New("无法读取应用信息")
	}
	executable, ok := meta["CFBundleExecutable"].(string)
	if !ok || !appLeaf(executable) || meta["CFBundlePackageType"] != "APPL" {
		return errors.New("应用信息无效")
	}
	st, err := os.Lstat(filepath.Join(contents, "MacOS", executable))
	if err != nil || !st.Mode().IsRegular() || st.Mode()&0111 == 0 || st.Size() == 0 {
		return errors.New("应用主程序不完整")
	}
	return nil
}

func unpackApplication(snapshot *os.File, work, apps string, progress restoreProgress, cancel func() bool) error {
	// Runs in the dedicated import child with no desktop session. Limit
	// parallel XZ decoders and avoid expanding a second, 2 GiB disk image.
	oldWorkers := workers
	workers = min(workers, 2)
	defer func() { workers = oldWorkers }()
	defer debug.SetMemoryLimit(debug.SetMemoryLimit(256 << 20))
	st, err := snapshot.Stat()
	if err != nil {
		return err
	}
	disk, err := dmg.NewDMG(io.NewSectionReader(restoreInput{snapshot, cancel}, 0, st.Size()))
	if err != nil {
		return err
	}
	defer disk.Close()
	part, err := disk.Partition("Apple_APFS")
	if err != nil || part == nil || part.SectorCount == 0 || part.SectorCount > (1<<63-1)/512 {
		return errors.New("未找到 APFS 应用卷")
	}
	part.BuffersNeeded = 32
	img := &image{path: "application.dmg", source: restoreInput{part, cancel}, size: int64(part.SectorCount) * 512}
	bundle, err := rootApplication(img)
	if err != nil {
		return err
	}
	target := filepath.Join(apps, bundle)
	if _, err := os.Lstat(target); !errors.Is(err, fs.ErrNotExist) {
		return errors.New("应用程序目录已有同名应用，已保留原安装")
	}
	dest := filepath.Join(work, bundle)
	progress("appcopy", 0, 0)
	err = extractWithLinks(img, bundle, dest, nil, func(_, size int64) {
		progress("appcopy", size, 0)
	}, func(path, target string) error { return appLink(dest, path, target) })
	if err != nil {
		return err
	}
	if err := validateApplication(dest); err != nil {
		return err
	}
	progress("appcommit", 0, 0)
	if cancel() {
		return restoreCancelled
	}
	return unix.Renameat2(unix.AT_FDCWD, dest, unix.AT_FDCWD, target, unix.RENAME_NOREPLACE)
}

func appDestination(files string) (string, error) {
	root := filepath.Join(files, "macos-full-import")
	cur := files
	for _, component := range []string{"macos-full-import", "System", "Volumes", "Data", "Applications"} {
		cur = filepath.Join(cur, component)
		st, err := os.Lstat(cur)
		if err != nil || !st.IsDir() {
			return "", errors.New("请先完成 macOS 导入，确认应用程序目录可用")
		}
	}
	if st, err := os.Lstat(filepath.Join(root, ".full-import-ready")); err != nil || !st.Mode().IsRegular() {
		return "", errors.New("请先完成 macOS 导入")
	}
	return cur, nil
}

func installApplication(src *os.File, files string, progress restoreProgress, cancel func() bool) error {
	session := filepath.Join(files, "macos-session")
	if err := os.Mkdir(session, 0700); err != nil && !errors.Is(err, fs.ErrExist) {
		return err
	}
	lock, err := os.OpenFile(filepath.Join(session, "boot.lock"), os.O_CREATE|os.O_RDWR|syscall.O_NOFOLLOW, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return errors.New("请先停止 macOS 会话再安装应用")
	}
	dest, err := appDestination(files)
	if err != nil {
		return err
	}
	work := filepath.Join(files, ".mine-application-work")
	if err := os.RemoveAll(work); err != nil {
		return err
	}
	if err := os.Mkdir(work, 0700); err != nil {
		return err
	}
	defer os.RemoveAll(work)
	var stat unix.Statfs_t
	if err := unix.Statfs(work, &stat); err != nil || uint64(stat.Bavail)*uint64(stat.Bsize) < 3<<30 {
		return errors.New("安装应用需要至少 3 GiB 可用空间")
	}
	snapshot, err := os.OpenFile(filepath.Join(work, "source.dmg"), os.O_RDWR|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	defer snapshot.Close()
	if err := snapshotAppImage(src, snapshot, progress, cancel); err != nil {
		return err
	}
	if err := unpackApplication(snapshot, work, dest, progress, cancel); err != nil {
		return fmt.Errorf("安装应用失败 %w", err)
	}
	return nil
}
