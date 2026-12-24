//go:build mine_restore_library

// SPDX-License-Identifier: GPL-3.0-or-later

package main

/*
#include <stdlib.h>
typedef int (*mine_restore_report)(const char*, long long, long long, void*);
static inline int report_restore(mine_restore_report report, const char *phase, long long done,
                                 long long total, void *context) {
    return report(phase, done, total, context);
}
*/
import "C"

import (
	"net/http"
	"os"
	"strings"
	"sync/atomic"
	"time"
	"unsafe"
)

//export MinePrepareDesktopIPSW
func MinePrepareDesktopIPSW(fd C.int, files, resources *C.char, password unsafe.Pointer, length C.int, automatic C.int, callback C.mine_restore_report, context unsafe.Pointer) C.int {
	if password == nil || length < 6 || length > 64 {
		return 1
	}
	opts := desktopOptions{C.GoBytes(password, length), automatic != 0}
	defer clear(opts.password)
	source := os.NewFile(uintptr(fd), "selected IPSW")
	if source == nil {
		return 1
	}
	defer source.Close()
	// fwprep requests the restore member keys from Apple's service using
	// the device's trusted roots. Bound the request when Wi-Fi is unavailable.
	if _, exists := os.LookupEnv("SSL_CERT_FILE"); !exists {
		const bundle = "/etc/ssl/certs/cacert.pem"
		if _, err := os.Stat(bundle); err == nil {
			os.Setenv("SSL_CERT_FILE", bundle)
		}
	}
	http.DefaultClient.Timeout = 30 * time.Second
	return reportImport(callback, context, func(report restoreProgress, cancel func() bool) error {
		return installMacRestore(source, C.GoString(files), C.GoString(resources), opts, report, cancel)
	})
}

//export MineInstallApplicationDMG
func MineInstallApplicationDMG(fd C.int, files *C.char, callback C.mine_restore_report, context unsafe.Pointer) C.int {
	source := os.NewFile(uintptr(fd), "selected DMG")
	if source == nil {
		return 1
	}
	defer source.Close()
	return reportImport(callback, context, func(report restoreProgress, cancel func() bool) error {
		return installApplication(source, C.GoString(files), report, cancel)
	})
}

func reportImport(callback C.mine_restore_report, context unsafe.Pointer, run func(restoreProgress, func() bool) error) C.int {
	send := func(phase string, done, total int64) bool {
		name := C.CString(phase)
		cancelled := C.report_restore(callback, name, C.longlong(done), C.longlong(total), context)
		C.free(unsafe.Pointer(name))
		return cancelled != 0
	}
	var cancelled atomic.Bool
	poll := func() {
		if send("poll", 0, 0) {
			cancelled.Store(true)
		}
	}
	poll()
	stop, stopped := make(chan struct{}), make(chan struct{})
	go func() {
		defer close(stopped)
		ticker := time.NewTicker(200 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-ticker.C:
				poll()
			case <-stop:
				return
			}
		}
	}()
	err := run(func(phase string, done, total int64) {
		if send(phase, done, total) {
			cancelled.Store(true)
		}
	}, cancelled.Load)
	close(stop)
	<-stopped
	if err != nil {
		if cancelled.Load() {
			err = restoreCancelled
		}
		send("error "+strings.ReplaceAll(err.Error(), "\n", " "), 0, 0)
		return 1
	}
	send("done", 0, 0)
	return 0
}
