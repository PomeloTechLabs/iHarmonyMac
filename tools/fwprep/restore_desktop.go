// SPDX-License-Identifier: GPL-3.0-or-later
package main

// Only called in the uncommitted, private restore tree. Nothing here
// migrates, resets or edits an existing user's account.
import (
	"crypto/rand"
	"crypto/sha512"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"

	plist "github.com/blacktop/go-plist"
	"golang.org/x/crypto/pbkdf2"
)

const desktopLogin = "vintage"
const desktopHome = "Users/mine-test" // ABI clients and the Finder helper use this home.
const desktopRecord = "private/var/db/dslocal/nodes/Default"

type desktopOptions struct {
	password  []byte
	automatic bool
}

func (o desktopOptions) validate() error {
	if len(o.password) < 6 || len(o.password) > 64 {
		return errors.New("桌面密码需要 6 至 64 个字符")
	}
	for _, c := range o.password {
		if c < 33 || c > 126 {
			return errors.New("请使用英文字母、数字或英文符号，不含空格")
		}
	}
	return nil
}

type desktopPlist = map[string]any

func readDesktopPlist(path string, optional bool) (desktopPlist, error) {
	value := desktopPlist{}
	data, err := os.ReadFile(path)
	if optional && errors.Is(err, fs.ErrNotExist) {
		return value, nil
	}
	if err != nil {
		return nil, err
	}
	if _, err := plist.Unmarshal(data, &value); err != nil || value == nil {
		return nil, fmt.Errorf("无法读取桌面配置 %s", filepath.Base(path))
	}
	return value, nil
}

func writeDesktopPlist(path string, value desktopPlist, mode fs.FileMode) error {
	data, err := plist.Marshal(value, plist.BinaryFormat)
	if err != nil {
		return err
	}
	return os.WriteFile(path, data, mode)
}

func addStaffMember(staff desktopPlist, key, name string) error {
	if staff[key] == nil {
		staff[key] = []string{name}
		return nil
	}
	list, ok := staff[key].([]any)
	if !ok {
		return fmt.Errorf("无效的 staff 字段 %s", key)
	}
	for _, entry := range list {
		if entry == name {
			return nil
		}
	}
	staff[key] = append(list, name)
	return nil
}

func createDesktopAccount(data string, opts desktopOptions) error {
	if err := opts.validate(); err != nil {
		return err
	}
	db := filepath.Join(data, desktopRecord)
	users, err := filepath.Glob(filepath.Join(db, "users", "*.plist"))
	if err != nil {
		return err
	}
	rootFound := false
	for _, path := range users {
		record, err := readDesktopPlist(path, false)
		if err != nil {
			return err
		}
		if filepath.Base(path) == "root.plist" {
			rootFound = true
		}
		for key, wanted := range map[string]string{"name": desktopLogin, "uid": "501", "home": "/" + desktopHome} {
			values, _ := record[key].([]any)
			for _, v := range values {
				if v == wanted {
					return errors.New("用户模板中已有桌面账户")
				}
			}
		}
	}
	if !rootFound {
		return errors.New("缺少系统用户模板")
	}
	for _, name := range []string{desktopHome, desktopRecord + "/users/" + desktopLogin + ".plist", "private/etc/kcpassword", "private/var/db/.AppleSetupDone"} {
		if _, err := os.Lstat(filepath.Join(data, name)); !errors.Is(err, fs.ErrNotExist) {
			return fmt.Errorf("不覆盖已有账户文件 %s", name)
		}
	}
	var id [16]byte
	var salt [32]byte
	rand.Read(id[:])
	rand.Read(salt[:])
	id[6] = (id[6] & 0x0f) | 0x40
	id[8] = (id[8] & 0x3f) | 0x80
	guid := fmt.Sprintf("%X-%X-%X-%X-%X", id[:4], id[4:6], id[6:8], id[8:10], id[10:])
	const rounds = 100000
	entropy := pbkdf2.Key(opts.password, salt[:], rounds, 128, sha512.New)
	shadow, err := plist.Marshal(desktopPlist{"SALTED-SHA512-PBKDF2": desktopPlist{
		"salt": salt[:], "iterations": rounds, "entropy": entropy}}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	account := desktopPlist{
		"name": []string{desktopLogin}, "realname": []string{desktopLogin},
		"uid": []string{"501"}, "gid": []string{"20"}, "shell": []string{"/bin/zsh"},
		"home": []string{"/" + desktopHome}, "generateduid": []string{guid},
		"passwd": []string{"********"}, "ShadowHashData": [][]byte{shadow},
		"authentication_authority": []string{";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"},
	}
	if err := writeDesktopPlist(filepath.Join(db, "users", desktopLogin+".plist"), account, 0600); err != nil {
		return err
	}
	staffPath := filepath.Join(db, "groups/staff.plist")
	staff, err := readDesktopPlist(staffPath, false)
	if err != nil {
		return err
	}
	if err := addStaffMember(staff, "users", desktopLogin); err != nil {
		return err
	}
	if err := addStaffMember(staff, "groupmembers", guid); err != nil {
		return err
	}
	if err := writeDesktopPlist(staffPath, staff, 0600); err != nil {
		return err
	}
	path := filepath.Join(data, "Library/Preferences/com.apple.loginwindow.plist")
	login, err := readDesktopPlist(path, true)
	if err != nil {
		return err
	}
	login["GuestEnabled"] = false
	login["lastUserName"] = desktopLogin
	delete(login, "autoLoginUser")
	delete(login, "autoLoginUserUID")
	if opts.automatic {
		login["autoLoginUser"] = desktopLogin
		login["autoLoginUserUID"] = 501
		// The optional legacy macOS login file is reversible. Never reuse
		// an external password or copy this file outside the private Data.
		pad := [...]byte{0x7d, 0x89, 0x52, 0x23, 0xd2, 0xbc, 0xdd, 0xea, 0xa3, 0xb9, 0x1f}
		encoded := make([]byte, 12*(1+len(opts.password)/12))
		copy(encoded, opts.password)
		for i := range encoded {
			encoded[i] ^= pad[i%len(pad)]
		}
		if err := os.WriteFile(filepath.Join(data, "private/etc/kcpassword"), encoded, 0600); err != nil {
			return err
		}
	}
	if err := writeDesktopPlist(path, login, 0644); err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(data, "private/var/db/.AppleSetupDone"), nil, 0600)
}

func seedDesktopHome(data string) error {
	home := filepath.Join(data, desktopHome)
	if err := os.MkdirAll(home, 0700); err != nil {
		return err
	}
	for _, locale := range []string{"Non_localized", "English.lproj"} {
		base := filepath.Join(data, "Library/User Template", locale)
		if err := filepath.WalkDir(base, func(path string, d fs.DirEntry, err error) error {
			if err != nil {
				return err
			}
			name, err := filepath.Rel(base, path)
			if err != nil {
				return err
			}
			dest := filepath.Join(home, name)
			if d.IsDir() {
				return os.MkdirAll(dest, 0700)
			}
			if !d.Type().IsRegular() {
				return errors.New("用户模板中存在非普通文件")
			}
			return copyFile(path, dest)
		}); err != nil {
			return err
		}
	}
	prefs := filepath.Join(home, "Library/Preferences")
	if err := os.MkdirAll(prefs, 0700); err != nil {
		return err
	}
	global := filepath.Join(prefs, ".GlobalPreferences.plist")
	settings, err := readDesktopPlist(global, true)
	if err != nil {
		return err
	}
	settings["AppleLanguages"] = []string{"zh-Hans-CN", "en-US"}
	settings["AppleLocale"] = "zh_CN"
	if err := writeDesktopPlist(global, settings, 0600); err != nil {
		return err
	}
	buddy := desktopPlist{"MiniBuddyShouldLaunchToResumeSetup": false, "MiniBuddyLaunchReason": 0}
	for _, k := range []string{"PreviousSystemVersion", "InitialSetupProductVersion", "LastPreLoginTasksPerformedVersion"} {
		buddy[k] = "27.2.1"
	}
	for _, k := range []string{"LastSeenBuddyBuildVersion", "PreviousBuildVersion", "LastPreLoginTasksPerformedBuild", "InitialSetupBuildVersion"} {
		buddy[k] = "26B131"
	}
	if err := writeDesktopPlist(filepath.Join(prefs, "com.apple.SetupAssistant.plist"), buddy, 0600); err != nil {
		return err
	}
	if err := writeDesktopPlist(filepath.Join(prefs, "com.apple.loginwindow.plist"), desktopPlist{"MiniBuddyLaunch": false}, 0600); err != nil {
		return err
	}
	// Safari uses the window preference on first launch. Its Start Page
	// can spawn several WebContent workers before the first navigation.
	// Seed both blank-page choices only if the template has no preferences.
	safari := filepath.Join(prefs, "com.apple.Safari.plist")
	if _, err := os.Lstat(safari); errors.Is(err, fs.ErrNotExist) {
		if err := writeDesktopPlist(safari, desktopPlist{"NewTabBehavior": 1, "NewWindowBehavior": 1}, 0600); err != nil {
			return err
		}
	} else if err != nil {
		return err
	}
	dock := filepath.Join(prefs, "com.apple.dock.plist")
	if _, err := os.Lstat(dock); errors.Is(err, fs.ErrNotExist) {
		tiles := []desktopPlist{}
		// Keep the original five tile IDs. The Apps tile also provides the
		// grid entry point on systems without a Spotlight receiver.
		for i, name := range []string{"Apps", "Utilities/Terminal", "TextEdit", "Calculator", "Utilities/Activity Monitor", "System Settings"} {
			file := desktopPlist{"_CFURLString": "file:///System/Applications/" + strings.ReplaceAll(name, " ", "%20") + ".app", "_CFURLStringType": 15}
			tile := desktopPlist{"file-label": filepath.Base(name), "file-type": 41, "file-data": file}
			tiles = append(tiles, desktopPlist{"GUID": 999 + i, "tile-type": "file-tile", "tile-data": tile})
		}
		if err := writeDesktopPlist(dock, desktopPlist{"version": 1, "mod-count": 2, "tilesize": 64, "show-recents": false, "persistent-apps": tiles, "persistent-others": []any{}}, 0600); err != nil {
			return err
		}
	}
	return os.WriteFile(filepath.Join(home, ".skipbuddy"), nil, 0600)
}

func prepareDesktop(root string, opts desktopOptions) error {
	data := filepath.Join(root, macDataPath)
	for _, dir := range []string{"Library/LaunchAgents", "Library/Preferences", "private/var/db/com.apple.xpc.roleaccountd.staging", "private/var/log/com.apple.xpc.launchd"} {
		if err := os.MkdirAll(filepath.Join(data, dir), 0755); err != nil {
			return err
		}
	}
	fstab := filepath.Join(data, "private/etc/fstab")
	if _, err := os.Lstat(fstab); errors.Is(err, fs.ErrNotExist) {
		if err := os.WriteFile(fstab, []byte("# Directory-backed system volume.\n"), 0644); err != nil {
			return err
		}
	}
	if err := createDesktopAccount(data, opts); err != nil {
		return err
	}
	if err := seedDesktopHome(data); err != nil {
		return err
	}
	library := filepath.Join(root, "System/Library")
	for job, flag := range map[string]string{"bootinstalld": "RunAtLoad", "bluetoothd": "Disabled"} {
		path := filepath.Join(library, "LaunchDaemons/com.apple."+job+".plist")
		cfg, err := readDesktopPlist(path, false)
		if err != nil {
			return err
		}
		cfg[flag] = true
		if err := writeDesktopPlist(path, cfg, 0644); err != nil {
			return err
		}
	}
	agent, err := readDesktopPlist(filepath.Join(library, "LaunchAgents/com.apple.coreservices.uiagent.plist"), false)
	if err != nil {
		return err
	}
	const resolver = "com.apple.coreservices.quarantine-resolver"
	services, ok := agent["MachServices"].(desktopPlist)
	if !ok || services[resolver] == nil || agent["Program"] == nil || agent["POSIXSpawnType"] == nil {
		return errors.New("缺少桌面服务配置")
	}
	job := desktopPlist{"Label": "dev.mine.setup.CoreServicesUIAgent", "Program": agent["Program"], "POSIXSpawnType": agent["POSIXSpawnType"], "MachServices": desktopPlist{resolver: services[resolver]}}
	return writeDesktopPlist(filepath.Join(library, "LaunchDaemons/dev.mine.setup.CoreServicesUIAgent.plist"), job, 0644)
}
