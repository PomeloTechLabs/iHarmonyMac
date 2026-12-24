// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"archive/zip"
	"bufio"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"syscall"

	"golang.org/x/sys/unix"
)

const (
	macRestoreBytes = 25595954706
	macRestoreSHA   = "233e85a09887579d47d0b195e7db72be7f204261059c6946f719acf6b300814f"
	macSystemMember = "141-12228-174.dmg.aea"
	macOSMember     = "141-12293-176.dmg.aea"
	macAppMember    = "141-12233-179.dmg"
	macAppPath      = "System/Volumes/Preboot/Cryptexes/App"
	macDataPath     = "System/Volumes/Data"
	macOSPath       = "System/Volumes/Preboot/Cryptexes/OS"
	macCachePath    = macOSPath + "/System/Library/dyld"
	macCacheName    = "dyld_shared_cache_arm64e"
	macSpaceNeeded  = 40 << 30
)

type restoreProgress func(stage string, done, total int64)

var restoreCancelled = errors.New("已取消镜像导入")

type restoreInput struct {
	io.ReaderAt
	cancel func() bool
}

func (r restoreInput) ReadAt(p []byte, off int64) (int, error) {
	if r.cancel() {
		return 0, restoreCancelled
	}
	return r.ReaderAt.ReadAt(p, off)
}

func verifyMacRestore(source *os.File, progress restoreProgress, cancel func() bool) (*zip.Reader, error) {
	info, err := source.Stat()
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() || info.Size() != macRestoreBytes {
		return nil, errors.New("请选择 macOS 27.2.1（26B131）的完整 Apple Silicon IPSW")
	}
	digest := sha256.New()
	reader := restoreInput{source, cancel}
	r := io.NewSectionReader(reader, 0, info.Size())
	buf := make([]byte, 4<<20)
	for done := int64(0); done < info.Size(); {
		n, err := r.Read(buf)
		if err != nil {
			return nil, fmt.Errorf("读取镜像: %w", err)
		}
		digest.Write(buf[:n])
		done += int64(n)
		if done%(64<<20) == 0 || done == info.Size() {
			progress("verify", done, info.Size())
		}
	}
	if hex.EncodeToString(digest.Sum(nil)) != macRestoreSHA {
		return nil, errors.New("镜像校验失败，请重新选择完整的 26B131 IPSW")
	}
	return zip.NewReader(reader, info.Size())
}

func macRestoreImage(source io.ReaderAt, archive *zip.Reader, scratch, name string) (*image, error) {
	for _, entry := range archive.File {
		if entry.Name != name {
			continue
		}
		// AppOS is a small deflated DMG. The two large volumes are
		// ZIP_STORED and can be read in place from the picked file.
		if name == macAppMember {
			const limit = 54525952
			if entry.Method != zip.Deflate || entry.UncompressedSize64 != limit {
				return nil, errors.New("应用卷大小或格式不匹配")
			}
			stream, err := entry.Open()
			if err != nil {
				return nil, err
			}
			defer stream.Close()
			path := filepath.Join(scratch, name)
			out, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
			if err != nil {
				return nil, err
			}
			n, err := io.Copy(out, io.LimitReader(stream, limit+1))
			closeErr := out.Close()
			if err != nil {
				return nil, err
			}
			if closeErr != nil {
				return nil, closeErr
			}
			if n != limit {
				return nil, io.ErrUnexpectedEOF
			}
			return openImage(path)
		}
		start, err := entry.DataOffset()
		if err != nil || entry.Method != zip.Store || start < 0 || start > macRestoreBytes ||
			entry.UncompressedSize64 > uint64(macRestoreBytes-start) {
			return nil, fmt.Errorf("镜像成员范围无效: %s", name)
		}
		size := int64(entry.UncompressedSize64)
		return openImageSource(filepath.Join(scratch, name), io.NewSectionReader(source, start, size), size)
	}
	return nil, fmt.Errorf("镜像缺少 %s", name)
}

func restoreLinkIndex(root string, out io.Writer) func(string, string) error {
	return func(path, target string) error {
		name, err := filepath.Rel(root, path)
		if err != nil || name == "." || !filepath.IsLocal(name) || len(name) >= 4096 ||
			len(target) == 0 || len(target) >= 4096 || strings.ContainsRune(target, 0) {
			return fmt.Errorf("无效的系统链接: %s", path)
		}
		if err := os.WriteFile(path, nil, 0600); err != nil {
			return err
		}
		var header [9]byte
		header[0] = 3
		binary.LittleEndian.PutUint32(header[1:], uint32(len(name)))
		binary.LittleEndian.PutUint32(header[5:], uint32(len(target)))
		for _, part := range [][]byte{header[:], []byte(name), []byte(target)} {
			if _, err := out.Write(part); err != nil {
				return err
			}
		}
		return nil
	}
}

func macRestoreIndexes(root string) error {
	executable, err := os.Create(filepath.Join(root, ".iharmony-executables"))
	if err != nil {
		return err
	}
	defer executable.Close()
	out := bufio.NewWriter(executable)
	err = filepath.WalkDir(root, func(path string, entry fs.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		if !entry.Type().IsRegular() {
			return nil
		}
		stat, err := entry.Info()
		if err != nil || stat.Mode().Perm()&0111 == 0 {
			return err
		}
		name, err := filepath.Rel(root, path)
		if err != nil || strings.ContainsAny(name, "\r\n") {
			return fmt.Errorf("无效的系统文件路径: %s", path)
		}
		_, err = fmt.Fprintln(out, name)
		return err
	})
	if err != nil {
		return err
	}
	return out.Flush()
}

func prepareRestoreCache(root string, progress restoreProgress) error {
	cache := filepath.Join(root, macCachePath)
	pac := filepath.Join(root, ".mine-native-cache")
	if err := os.Mkdir(pac, 0700); err != nil {
		return err
	}
	if err := machoCmd([]string{filepath.Join(root, "usr/lib/dyld"), filepath.Join(pac, "dyld")}, false); err != nil {
		return err
	}
	if err := os.Rename(filepath.Join(pac, "dyld"), filepath.Join(root, "usr/lib/dyld")); err != nil {
		return err
	}
	paths, err := filepath.Glob(filepath.Join(cache, macCacheName+"*"))
	if err != nil {
		return err
	}
	// The native loader consumes the original cache, including chain metadata.
	paths = append(paths, filepath.Join(root, "usr/lib/dyld"))
	var manifest strings.Builder
	count := 0
	for _, path := range paths {
		switch filepath.Ext(path) {
		case ".atlas", ".symbols", ".map":
			continue
		}
		progress("cache", int64(count), 83)
		f, err := os.Open(path)
		if err != nil {
			return err
		}
		h := sha256.New()
		size, err := io.Copy(h, f)
		f.Close()
		if err != nil {
			return err
		}
		kind := "base"
		if filepath.Base(path) == "dyld" {
			kind = "original"
			if err := copyFile(path, filepath.Join(pac, "dyld")); err != nil {
				return err
			}
		}
		fmt.Fprintf(&manifest, "%s %s %d %x\n", kind, filepath.Base(path), size, h.Sum(nil))
		count++
	}
	if count != 83 {
		return fmt.Errorf("共享缓存缺项，读到 %d 项", count)
	}
	progress("cache", int64(count), int64(count))
	return os.WriteFile(filepath.Join(pac, "inputs.txt"), []byte(manifest.String()), 0600)
}

func installMacRestore(source *os.File, files, resources string, opts desktopOptions, progress restoreProgress, cancel func() bool) error {
	if err := opts.validate(); err != nil {
		return err
	}
	inputStat, err := source.Stat()
	if err != nil {
		return err
	}
	if !inputStat.Mode().IsRegular() || inputStat.Size() != macRestoreBytes {
		return errors.New("请选择 macOS 27.2.1（26B131）的完整 Apple Silicon IPSW")
	}
	dest := filepath.Join(files, "macos-full-import")
	if _, err := os.Lstat(dest); !errors.Is(err, fs.ErrNotExist) {
		return errors.New("已有系统卷，请保留原卷并直接启动")
	}
	lock, err := os.OpenFile(filepath.Join(files, ".mine-restore.lock"), os.O_CREATE|os.O_RDWR|syscall.O_NOFOLLOW, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return errors.New("已有一个镜像导入任务")
	}
	work := filepath.Join(files, ".mine-restore-work")
	if err := os.RemoveAll(work); err != nil {
		return err
	}
	if err := os.Mkdir(work, 0700); err != nil {
		return err
	}
	defer os.RemoveAll(work)
	if err := checkMacRestoreSpace(work); err != nil {
		return err
	}
	progress("verify", 0, macRestoreBytes)
	archive, err := verifyMacRestore(source, progress, cancel)
	if err != nil {
		return err
	}
	root := filepath.Join(work, "system")
	if err := os.Mkdir(root, 0700); err != nil {
		return err
	}
	linkFile, err := os.Create(filepath.Join(root, ".hsl-links"))
	if err != nil {
		return err
	}
	defer linkFile.Close()
	index := bufio.NewWriter(linkFile)
	if _, err := index.WriteString("HSLLINK1\n"); err != nil {
		return err
	}
	link := restoreLinkIndex(root, index)
	reader := restoreInput{source, cancel}
	system, err := macRestoreImage(reader, archive, work, macSystemMember)
	if err != nil {
		return err
	}
	copyVolume := func(stage string, img *image, from, path string, skip func(string) bool) error {
		progress(stage, 0, 0)
		return extractWithLinks(img, from, path, skip, func(_ int64, bytes int64) {
			progress(stage, bytes, 0)
		}, link)
	}
	if err := copyVolume("system", system, "", root, func(p string) bool {
		return p == ".file" || p == "System/Library/Templates/Data"
	}); err != nil {
		return err
	}
	data := filepath.Join(root, macDataPath)
	if err := copyVolume("data", system, "System/Library/Templates/Data", data, func(p string) bool {
		return p == ".file"
	}); err != nil {
		return err
	}
	osImage, err := macRestoreImage(reader, archive, work, macOSMember)
	if err != nil {
		return err
	}
	if err := copyVolume("cryptex", osImage, "", filepath.Join(root, macOSPath), func(p string) bool {
		return p == ".file" || strings.HasSuffix(p, ".symbols") && strings.Contains(p, macCacheName)
	}); err != nil {
		return err
	}
	app, err := macRestoreImage(reader, archive, work, macAppMember)
	if err != nil {
		return err
	}
	defer app.Close()
	if err := copyVolume("apps", app, "", filepath.Join(root, macAppPath), func(p string) bool { return p == ".file" }); err != nil {
		return err
	}
	if err := index.Flush(); err != nil {
		return err
	}
	if err := linkFile.Close(); err != nil {
		return err
	}
	if cancel() {
		return restoreCancelled
	}
	progress("desktop", 0, 0)
	if err := prepareDesktop(root, opts); err != nil {
		return fmt.Errorf("准备桌面: %w", err)
	}
	if err := prepareRestoreCache(root, progress); err != nil {
		return err
	}
	if err := stageRestoreRuntime(root, resources); err != nil {
		return err
	}
	progress("index", 0, 0)
	if err := macRestoreIndexes(root); err != nil {
		return err
	}
	if cancel() {
		return restoreCancelled
	}
	after, err := source.Stat()
	if err != nil {
		return err
	}
	if after.Size() != inputStat.Size() || after.ModTime() != inputStat.ModTime() ||
		after.Sys().(*syscall.Stat_t).Ctim != inputStat.Sys().(*syscall.Stat_t).Ctim {
		return errors.New("导入时 IPSW 文件发生变化，请重新选择文件")
	}
	for _, name := range []string{"sbin/launchd", "usr/lib/dyld", macCachePath + "/" + macCacheName,
		macAppPath + "/System/Applications/Safari.app/Contents/MacOS/Safari",
		macDataPath + "/" + desktopRecord + "/users/" + desktopLogin + ".plist",
		"System/Library/CoreServices/Finder.app/Contents/MacOS/Finder",
		macDataPath + "/private/var/db/DarwinDirectory/local/recordStore.data"} {
		if info, err := os.Lstat(filepath.Join(root, name)); err != nil || !info.Mode().IsRegular() || info.Size() == 0 {
			return fmt.Errorf("启动所需文件缺失: %s", name)
		}
	}
	if err := os.WriteFile(filepath.Join(root, ".mine-desktop-v1"), []byte("26B131\n"), 0600); err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(root, ".full-import-ready"), nil, 0600); err != nil {
		return err
	}
	progress("commit", 0, 0)
	return unix.Renameat2(unix.AT_FDCWD, root, unix.AT_FDCWD, dest, unix.RENAME_NOREPLACE)
}

func runRestoreCLI(args []string) error {
	if len(args) != 3 {
		return errors.New("usage: fwprep install-macos LOCAL.ipsw FILES RESOURCES")
	}
	f, err := os.Open(args[0])
	if err != nil {
		return err
	}
	defer f.Close()
	// A CLI fixture reads its local account secret from stdin, never argv.
	line, err := bufio.NewReader(io.LimitReader(os.Stdin, 66)).ReadString('\n')
	if err != nil && !errors.Is(err, io.EOF) {
		return err
	}
	opts := desktopOptions{[]byte(strings.TrimRight(line, "\r\n")), true}
	defer clear(opts.password)
	return installMacRestore(f, args[1], args[2], opts, func(stage string, done, total int64) {
		fmt.Printf("%s %d %d\n", stage, done, total)
	}, func() bool { return false })
}

func checkMacRestoreSpace(path string) error {
	var stat unix.Statfs_t
	if err := unix.Statfs(path, &stat); err != nil {
		return err
	}
	if uint64(stat.Bavail)*uint64(stat.Bsize) < macSpaceNeeded {
		return errors.New("设备存储不足，首次准备系统需要至少 40 GiB 可用空间")
	}
	return nil
}

func stageRestoreRuntime(root, resources string) error {
	for _, item := range []struct{ source, target string }{
		{"mine-mount-bindfs", "sbin/mount_bindfs"},
		{"arm64e/reims-graphics.bundle/Contents/Info.plist", macDataPath + "/Library/GPUBundles/reims-graphics.bundle/Contents/Info.plist"},
		{"arm64e/reims-graphics.bundle/Contents/MacOS/reims-graphics", macDataPath + "/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics"},
		{"arm64e/reims-graphics.bundle/Contents/Resources/wire-version-3", macDataPath + "/Library/GPUBundles/reims-graphics.bundle/Contents/Resources/wire-version-3"},
	} {
		target := filepath.Join(root, item.target)
		if err := os.MkdirAll(filepath.Dir(target), 0755); err != nil {
			return err
		}
		if err := copyFile(filepath.Join(resources, item.source), target); err != nil {
			return err
		}
		if strings.HasSuffix(target, "mount_bindfs") || strings.HasSuffix(target, "/reims-graphics") {
			if err := os.Chmod(target, 0755); err != nil {
				return err
			}
		}
	}
	return nil
}
