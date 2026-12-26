// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"encoding/binary"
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
	"github.com/blacktop/go-apfs/pkg/disk/hfsplus"
	"github.com/blacktop/go-apfs/types"
	"golang.org/x/sys/unix"
)

const (
	appLinkAttr   = "user.hsl.symlink-target.v1"
	minAppDMGSize = 512
	maxAppDMGSize = 8 << 30
)

var wrongAppImage = errors.New("不支持此安装包，请确认文件为未加密的 macOS 应用 DMG")

func isRawAPFS(r io.ReaderAt) bool {
	var magic [4]byte
	_, err := r.ReadAt(magic[:], 32)
	return err == nil && bytes.Equal(magic[:], []byte("NXSB"))
}

func isRawHFSPlus(r io.ReaderAt) bool {
	var sig [2]byte
	if _, err := r.ReadAt(sig[:], 1024); err != nil {
		return false
	}
	v := hfsplus.Signature(binary.BigEndian.Uint16(sig[:]))
	return v == hfsplus.HFSPlusSigWord || v == hfsplus.HFSXSigWord
}

func looksLikeAppImage(src *os.File, size int64) bool {
	if size < minAppDMGSize || size > maxAppDMGSize {
		return false
	}
	var tail [4]byte
	if _, err := src.ReadAt(tail[:], size-512); err == nil && bytes.Equal(tail[:], []byte("koly")) {
		return true
	}
	return isRawAPFS(src) || isRawHFSPlus(src)
}

// Parse only a private snapshot, even when the picker returned a mutable file.
// Never run installer scripts or create host symlinks.
func snapshotAppImage(src, dst *os.File, size int64, progress restoreProgress, cancel func() bool) error {
	if cancel() {
		return restoreCancelled
	}
	if !looksLikeAppImage(src, size) {
		return wrongAppImage
	}
	progress("appverify", 0, size)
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
		done += int64(n)
		if done%(32<<20) == 0 || done == size {
			progress("appverify", done, size)
		}
	}
	return nil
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
		if strings.HasPrefix(ent.Name, ".") || !appLeaf(ent.Name) {
			return "", wrongAppImage
		}
		if bundle != "" {
			return "", errors.New("DMG 中包含多个 .app，暂不支持自动选择")
		}
		bundle = ent.Name
	}
	if bundle == "" {
		return "", errors.New("DMG 中未找到可安装的 .app 应用包")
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

func commitApplication(dest, apps, bundle string, progress restoreProgress, cancel func() bool) error {
	if err := validateApplication(dest); err != nil {
		return err
	}
	progress("appcommit", 0, 0)
	if cancel() {
		return restoreCancelled
	}
	target := filepath.Join(apps, bundle)
	return unix.Renameat2(unix.AT_FDCWD, dest, unix.AT_FDCWD, target, unix.RENAME_NOREPLACE)
}

func unpackAPFSApplication(source io.ReaderAt, size int64, work, apps string, progress restoreProgress, cancel func() bool) error {
	img := &image{path: "application.dmg", source: restoreInput{source, cancel}, size: size}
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
	err = extractWithLinks(img, bundle, dest, nil, func(_, copied int64) {
		progress("appcopy", copied, 0)
	}, func(path, linkTarget string) error { return appLink(dest, path, linkTarget) })
	if err != nil {
		return err
	}
	return commitApplication(dest, apps, bundle, progress, cancel)
}

func safeRelativePath(rel string) bool {
	if rel == "" || !filepath.IsLocal(rel) {
		return false
	}
	for _, comp := range strings.Split(rel, "/") {
		if !appLeaf(comp) {
			return false
		}
	}
	return true
}

func hfsIsSymlink(fr *hfsplus.FileRecord) bool {
	if (fr.FileInfo.BSDInfo.FileMode & 0o170000) == syscall.S_IFLNK {
		return true
	}
	return fr.FileInfo.UserInfo.FileType == hfsplus.OSType(hfsplus.SymLinkFileType) &&
		fr.FileInfo.UserInfo.FileCreator == hfsplus.OSType(hfsplus.SymLinkCreator)
}

func unpackHFSApplication(source io.ReaderAt, work, apps string, progress restoreProgress, cancel func() bool) error {
	vol, err := hfsplus.New(restoreInput{source, cancel})
	if err != nil {
		return fmt.Errorf("无法读取 HFS+ 应用卷: %w", err)
	}
	files, err := vol.Files()
	if err != nil {
		return fmt.Errorf("无法遍历 HFS+ 应用卷: %w", err)
	}
	var bundle string
	for _, fr := range files {
		trimmed := strings.TrimPrefix(fr.Path(), "/")
		top, rest, ok := strings.Cut(trimmed, "/")
		if !ok || rest == "" || strings.HasPrefix(top, ".") || !strings.HasSuffix(top, ".app") {
			continue
		}
		if !appLeaf(top) {
			return wrongAppImage
		}
		if bundle == "" {
			bundle = top
		} else if bundle != top {
			return errors.New("DMG 中包含多个 .app，暂不支持自动选择")
		}
	}
	if bundle == "" {
		return errors.New("DMG 中未找到可安装的 .app 应用包")
	}
	target := filepath.Join(apps, bundle)
	if _, err := os.Lstat(target); !errors.Is(err, fs.ErrNotExist) {
		return errors.New("应用程序目录已有同名应用，已保留原安装")
	}
	dest := filepath.Join(work, bundle)
	if err := os.MkdirAll(dest, 0o755); err != nil {
		return err
	}
	prefix := bundle + "/"
	progress("appcopy", 0, 0)
	buf := make([]byte, 1<<20)
	var copied int64
	var lastReported int64
	for _, fr := range files {
		if cancel() {
			return restoreCancelled
		}
		trimmed := strings.TrimPrefix(fr.Path(), "/")
		if !strings.HasPrefix(trimmed, prefix) {
			continue
		}
		rel := strings.TrimPrefix(trimmed, prefix)
		if !safeRelativePath(rel) {
			return errors.New("应用内路径无效")
		}
		outPath := filepath.Join(dest, filepath.FromSlash(rel))
		if err := os.MkdirAll(filepath.Dir(outPath), 0o755); err != nil {
			return err
		}
		if hfsIsSymlink(fr) {
			expected := fr.FileInfo.DataFork.LogicalSize
			if expected == 0 || expected >= 4096 {
				return errors.New("应用内链接无效")
			}
			raw, err := io.ReadAll(io.LimitReader(fr.Reader(), 4097))
			if err != nil {
				return err
			}
			if uint64(len(raw)) != expected {
				return errors.New("应用内链接数据不完整")
			}
			if err := appLink(dest, outPath, string(raw)); err != nil {
				return err
			}
			continue
		}
		mode := fr.FileInfo.BSDInfo.FileMode
		ftype := mode & 0o170000
		if ftype != 0 && ftype != syscall.S_IFREG {
			return fmt.Errorf("应用包含不支持的文件类型: %s", rel)
		}
		if fr.FileInfo.UserInfo.FileType == hfsplus.HardLinkFileType &&
			fr.FileInfo.UserInfo.FileCreator == hfsplus.HFSPlusCreator {
			return fmt.Errorf("暂不支持 HFS+ 硬链接文件: %s", rel)
		}
		perm := fs.FileMode(mode) & 0o777
		if perm == 0 {
			perm = 0o644
		}
		out, err := os.OpenFile(outPath, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
		if err != nil {
			return err
		}
		written, copyErr := io.CopyBuffer(out, fr.Reader(), buf)
		chmodErr := out.Chmod(perm | 0o400)
		closeErr := out.Close()
		if copyErr != nil {
			return copyErr
		}
		if uint64(written) != fr.FileInfo.DataFork.LogicalSize {
			return fmt.Errorf("应用文件数据不完整: %s", rel)
		}
		if chmodErr != nil {
			return chmodErr
		}
		if closeErr != nil {
			return closeErr
		}
		copied += written
		if copied-lastReported >= (4 << 20) {
			lastReported = copied
			progress("appcopy", copied, 0)
		}
	}
	progress("appcopy", copied, 0)
	return commitApplication(dest, apps, bundle, progress, cancel)
}

func validPartitionSize(part *dmg.Partition) (int64, bool) {
	if part == nil || part.SectorCount == 0 || part.SectorCount > (1<<63-1)/512 {
		return 0, false
	}
	return int64(part.SectorCount) * 512, true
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
	disk, dmgErr := dmg.NewDMG(io.NewSectionReader(restoreInput{snapshot, cancel}, 0, st.Size()))
	if dmgErr == nil {
		defer disk.Close()
		if part, err := disk.Partition("Apple_APFS"); err == nil {
			if size, ok := validPartitionSize(part); ok {
				part.BuffersNeeded = 32
				return unpackAPFSApplication(part, size, work, apps, progress, cancel)
			}
		}
		if part, err := disk.Partition("Apple_HFS"); err == nil {
			if _, ok := validPartitionSize(part); ok {
				part.BuffersNeeded = 32
				return unpackHFSApplication(part, work, apps, progress, cancel)
			}
		}
		// Fallback for custom-named or partitionless UDIF images.
		for i := range disk.Partitions {
			part := &disk.Partitions[i]
			size, ok := validPartitionSize(part)
			if !ok {
				continue
			}
			part.BuffersNeeded = 32
			r := restoreInput{part, cancel}
			if isRawAPFS(r) {
				return unpackAPFSApplication(part, size, work, apps, progress, cancel)
			}
			if isRawHFSPlus(r) {
				return unpackHFSApplication(part, work, apps, progress, cancel)
			}
		}
		return errors.New("未找到可识别的 APFS 或 HFS+ 应用卷")
	}
	if errors.Is(dmgErr, dmg.ErrEncrypted) {
		return errors.New("暂不支持加密的 DMG 安装包")
	}
	if errors.Is(dmgErr, restoreCancelled) {
		return restoreCancelled
	}
	// Raw uncompressed APFS / HFS+ disk image without UDIF trailer.
	raw := restoreInput{snapshot, cancel}
	if isRawAPFS(raw) {
		return unpackAPFSApplication(snapshot, st.Size(), work, apps, progress, cancel)
	}
	if isRawHFSPlus(raw) {
		return unpackHFSApplication(snapshot, work, apps, progress, cancel)
	}
	return wrongAppImage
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
	st, err := src.Stat()
	if err != nil || !st.Mode().IsRegular() || st.Size() < minAppDMGSize || st.Size() > maxAppDMGSize {
		return wrongAppImage
	}
	size := st.Size()
	work := filepath.Join(files, ".mine-application-work")
	if err := os.RemoveAll(work); err != nil {
		return err
	}
	if err := os.Mkdir(work, 0700); err != nil {
		return err
	}
	defer os.RemoveAll(work)
	required := max(uint64(3<<30), uint64(size)*2+uint64(1<<30))
	var stat unix.Statfs_t
	if err := unix.Statfs(work, &stat); err != nil || uint64(stat.Bavail)*uint64(stat.Bsize) < required {
		return fmt.Errorf("安装应用需要至少 %.1f GiB 可用空间", float64(required)/float64(1<<30))
	}
	snapshot, err := os.OpenFile(filepath.Join(work, "source.dmg"), os.O_RDWR|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	defer snapshot.Close()
	if err := snapshotAppImage(src, snapshot, size, progress, cancel); err != nil {
		return err
	}
	if err := unpackApplication(snapshot, work, dest, progress, cancel); err != nil {
		if errors.Is(err, restoreCancelled) {
			return restoreCancelled
		}
		return fmt.Errorf("安装应用失败：%w", err)
	}
	return nil
}
