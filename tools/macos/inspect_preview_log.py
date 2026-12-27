#!/usr/bin/env python3
"""Read a bounded iHarmonyMac diagnostics ZIP in memory and summarize each launch."""
import argparse
import json
import re
from pathlib import Path
from zipfile import ZipFile

LIMIT = 128 * 1024
DESKTOP_SLOTS = 208 + 6 + 64  # ordinary, reserved and high-RAM slots
ACTIVE = "session.log"
BOTH = ["session-older.log", ACTIVE]
UI_SERVICES = ("UIKitSystem", "amsaccountsd", "mobiletimerd", "calaccessd",
               "remindd", "communicationtrustd", "CoreAuthentication.agent",
               "SafariPlatformSupport.Helper", "SetStoreUpdateService", "devicecheckd",
               "contentlinkingd", "adprivacyd", "geod", "csnameddatad")
ACCOUNT_SERVICES = ("akd", "appleaccountd", "AuthKitUIMacService", "appleidsetupd", "cdpd",
                    "amsaccountsd", "adid", "ctkd", "followupd", "biometrickitd")
AUDIO = r"(?:coreaudiod|audiomxd|com\.apple\.audio\.SandboxHelper)"
# Keep in sync with account_component in mac_diagnostics.h. No free-form labels.
ACCOUNT = (r"(?:AppleIDSettings|akd|appleaccountd|appleidsetupd|accountsd|AuthKitUIMacService|"
           r"AuthKitUIService|AuthenticationServicesAgent|authd|coreauthd|biometrickitd|cdpd|cloudd|bird|swcd|apsd|"
           r"identityservicesd|imagent|amsaccountsd|amsengagementd|amsondevicestoraged|App Store|"
           r"appstored|appstoreagent|appstorecomponentsd|storeaccountd|storekitd|storekitagent|"
           r"syncdefaultsd|cloudphotod|photolibraryd|followupd|adid|ctkd)")
ACCOUNT_FAULT = re.compile(r"guest fault component=(" + ACCOUNT +
                           r") pid=([1-9][0-9]{0,9}) signal=([0-9]{1,2}) code=([0-9]{1,3})")
WORKER = (r"(?:WeChat|WeChatAppEx(?:Helper|GPU|Renderer|Plugin)?|"
          r"com\.apple\.WebKit\.(?:GPU|WebContent|Networking))")
PROCESS = (r"(?:WindowServer|iconservicesagent|GeneralSettings|AboutExtension|DisplaysExt|"
           + WORKER + "|" + AUDIO + "|" + ACCOUNT + ")")
WAIT = re.compile(r"guest exit component=(" + PROCESS + r") pid=[1-9][0-9]{0,9} status=([0-9]{1,10})")
REAPER = re.compile(r"guest (lost|reaped) pid=[1-9][0-9]{0,9} (signal|exit)=([0-9]{1,3}) component=(" +
                    PROCESS + r")")


WORKER_EVENT = re.compile(
    r"guest (exec|exit|fault) component=(" + WORKER + r")"
    r"(?: pid=([1-9][0-9]{0,9}) (?:status=([0-9]{1,5})|signal=([0-9]{1,2}) code=([0-9]{1,3})))?")
FAULT_ADDR_CLASSES = ("null", "low", "ro_cache", "wr_cache", "app_text",
                      "guest_other", "wide", "noncanonical", "host")
FAULT_SITE = re.compile(
    r"guest site pid=([1-9][0-9]{0,9}) tid=([1-9][0-9]{0,9}) signal=(4|5|7|8|11) code=([0-9]{1,3}) "
    r"text=([0-2]) word=([0-9]{1,10}) caller=([0-2]) callWord=([0-9]{1,10})"
    r"(?: addrClass=([0-8]) primary=([01]))?")


def observe_worker(run, event, mono):
    """Preserve ordering without attributing an exec to a particular client or PID.

    Concurrent threads may send several reports before one wait status. Keep
    the observations separate. A relative word is meaningful only for the
    matching image build. Do not retain input lines, addresses or paths.
    """
    record = dict(mono_ms=mono)
    if match := WORKER_EVENT.fullmatch(event):
        action, name, pid, status, sig, code = match.groups()
        if pid and not 1 < int(pid) <= 2147483647:
            return
        if action == "fault" and sig and 1 <= int(sig) <= 64 and int(code) <= 255:
            record.update(guest_pid=int(pid), signal=int(sig), code=int(code))
            # An exec burst can evict early faults from the 48-event timeline.
            # Count validated reports, not exits or distinct processes.
            counts = run.setdefault("guest_worker_fault_reports", {}).setdefault(name, {})
            key = f"signal_{int(sig)}"
            counts[key] = counts.get(key, 0) + 1
        elif action == "exit" and status and int(status) <= 65535:
            record.update(guest_pid=int(pid), wait_status=int(status))
        elif action != "exec" or pid:
            return
        record.update(action=action, component=name)
    elif site := FAULT_SITE.fullmatch(event):
        pid, tid, sig, code, text, word, caller, call = map(int, site.groups()[:8])
        if (pid <= 1 or max(pid, tid, word, call) > 2147483647 or code > 255
                or (not text and word) or (not caller and call)):
            return
        record.update(action="site", guest_pid=pid, thread=tid, signal=sig, code=code,
                      text=text, word=word, caller=caller, call_word=call)
        if site.group(9) is not None:
            record.update(addr_class=FAULT_ADDR_CLASSES[int(site.group(9))],
                          primary=site.group(10) == "1")
    else:
        return
    history = run.setdefault("guest_worker_events", [])
    history.append(record)
    del history[:-48]


def observe_process(run, event, mono=None):
    """Count observations only. Neither a SIGTERM nor a new exec proves a restart."""
    if not event.startswith("guest "):
        return
    if mono is not None:
        observe_worker(run, event, mono)
    overflow = re.fullmatch(r"guest overflow pid=([0-9]{1,10}) slot=([0-9]{3}) fork=([01])", event)
    if overflow:
        pid, slot, forked = map(int, overflow.groups())
        if 1 < pid <= 2147483647 and 214 <= slot < DESKTOP_SLOTS:
            history = run.setdefault("overflow_starts", [])
            history.append(dict(mono_ms=mono, guest_pid=pid, slot=slot, fork=bool(forked)))
            del history[:-16]
        return
    tier = re.fullmatch(r"guest ram tier totalMiB=([0-9]{1,7}) ceilingMiB=([0-9]{1,5}) extraSlots=([0-9]{1,3})", event)
    if tier:
        total, ceiling, extra = map(int, tier.groups())
        if 0 < total <= 1048576 and 0 < ceiling <= 16384 and extra <= 128:
            run["guest_ram_tier"] = dict(total_mib=total, ceiling_mib=ceiling, extra_slots=extra)
        return
    library = re.fullmatch(r"guest library pid=([0-9]{1,10}) stage=3 sizeKiB=([0-9]{1,6}) sameKiB=([0-9]{1,6})", event)
    if library:
        pid, size, same = map(int, library.groups())
        if 1 < pid <= 2147483647 and 4096 <= size <= 262144 and not size % 16 and same <= size and not same % 4:
            # Byte matches at exec are not a measurement of ongoing physical sharing.
            history = run.setdefault("library_page_samples", [])
            history.append(dict(mono_ms=mono, guest_pid=pid, size_kib=size, same_kib=same))
            del history[:-16]
        return
    queued = re.fullmatch(
        r"guest queued agent kind=([3-6]) work=([01]) ageMs=([0-9]{1,7}) slotOk=([01]) "
        r"KiB=([0-9]{1,10}) pendingKiB=([0-9]{1,8})(?: loadedMiB=([0-9]{1,2}))?", event)
    if queued:
        kind, work, age, granted, total, pending, loaded = map(int, queued.groups("0"))
        if loaded > 64 or (loaded and not (work and granted)):
            return
        if age <= 3600000 and 0 < total <= 2147483647 and pending <= DESKTOP_SLOTS * 320 * 1024:
            # Binding age is independent of both launchd's denial count and exec.
            history = run.setdefault("queued_agent_samples", [])
            history.append(dict(mono_ms=mono, service=UI_SERVICES[kind-1], work_pending=bool(work),
                                binding_age_ms=age, slot_granted=bool(granted), estimated_kib=total,
                                reserved_growth_kib=pending))
            if loaded:
                history[-1]["loaded_window_mib"] = loaded
            del history[:-32]
        return
    socket = re.fullmatch(
        r"guest socket demand=([012456]) resumed=([01]) vacancies=([0-9]{1,3}) pendingKiB=([0-9]{1,8}) slotOk=([01])", event)
    if socket:
        source, resumed, free, pending, granted = map(int, socket.groups())
        if (not resumed or source == 4) and free <= 159 and pending <= DESKTOP_SLOTS * 320 * 1024:
            history = run.setdefault("socket_demand_samples", [])
            history.append(dict(mono_ms=mono, source=source, resumed=bool(resumed),
                                ordinary_vacancies=free, pending_kib=pending, slot_granted=bool(granted)))
            del history[:-32]
        return
    if event.startswith("guest idle "):
        policy = re.fullmatch(r"guest idle pageout requested=([01]) enabled=([01])", event)
        if policy:
            requested, enabled = map(int, policy.groups())
            if enabled <= requested:
                run["idle_pageout_requested"] = bool(requested)
                run["idle_pageout_enabled"] = bool(enabled)
            return
        count = r"(0|[1-9][0-9]{0,8})"
        checks = re.fullmatch(
            rf"guest idle checks samples={count} idle={count} allowed={count} drained={count} resident={count}", event)
        if checks:
            samples, idle, allowed, drained, resident = map(int, checks.groups())
            if resident <= drained <= allowed <= idle <= samples <= 100_000_000:
                history = run.setdefault("idle_check_samples", [])
                history.append(dict(mono_ms=mono, samples=samples, idle=idle, allowed=allowed,
                                    drained=drained, resident=resident))
                del history[:-32]
            return
        paging = re.fullmatch(
            rf"guest idle paging open=([01]) attempts={count} acceptedKiB={count} failed={count} slow={count}", event)
        if paging:
            opened, attempts, accepted, failed, slow = map(int, paging.groups())
            if failed + slow <= attempts <= 10_000_000 and accepted <= (attempts - failed) * 64:
                # Cumulative hint bytes accepted by the OS, not measured reclaimed memory.
                history = run.setdefault("idle_paging_samples", [])
                history.append(dict(mono_ms=mono, open=bool(opened), attempts=attempts, accepted_hint_kib=accepted,
                                    failed=failed, slow=slow))
                del history[:-32]
        return
    trim = re.fullmatch(
        r"guest cache trim active=([01]) paced=([01]) live=(\d{1,3}) measured=(\d{1,3}) "
        r"privateMiB=(\d{1,7}) pendingMiB=(\d{1,5}) availMiB=(\d{1,7}) freeMiB=(\d{1,7}) volatileKiB=(\d{1,10})", event)
    if trim:
        active, paced, live, measured, mem, pending, avail, free, advised = map(int, trim.groups())
        if (paced <= active and measured <= live <= DESKTOP_SLOTS and mem <= 1048576
                and pending <= live * 320 and free <= avail <= 1048576 and advised <= 2147483647):
            history = run.setdefault("cache_trim_samples", [])
            history.append(dict(mono_ms=mono, active=bool(active), paced=bool(paced), live=live, measured=measured,
                                private_mib=mem, pending_mib=pending, available_mib=avail, free_mib=free,
                                volatile_advised_kib=advised))
            del history[:-32]
        return
    resident = re.fullmatch(
        r"guest resident samples fresh=([0-9]{1,3}) reused=([0-9]{1,3}) missing=([0-9]{1,3}) notices=([0-9]{1,3})", event)
    if resident:
        fresh, reused, missing, notices = map(int, resident.groups())
        if fresh + reused + missing <= 480 and notices <= fresh:
            # A notice is an invitation to trim. It does not measure bytes released.
            snapshots = run.setdefault("cache_pressure_samples", [])
            snapshots.append(dict(fresh=fresh, reused=reused, missing=missing, notices=notices))
            del snapshots[:-16]
        return
    deferred = re.fullmatch(
        r"guest launch deferred page=([01]) live=([0-9]{1,3}) measured=([0-9]{1,3}) "
        r"KiB=([0-9]{1,10}) pendingKiB=([0-9]{1,8}) spareMiB=([0-9]{1,3})( paced=1)?", event)
    if deferred:
        page, live, measured, total, pending, spare = map(int, deferred.groups()[:6])
        paced = bool(deferred[7])
        # defer_window can also reject a pending launch below the crowded watermark.
        floor = (3072 if paced else 4096 if pending else 4864) + 20 * (live - measured)
        if ((1 if paced else 176 if page else 184) <= live <= DESKTOP_SLOTS and measured <= live and measured * 5 >= live * 4
                and floor * 1024 <= total <= 2147483647
                and pending <= live * 320 * 1024 and spare <= 640):
            history = run.setdefault("deferred_launch_samples", [])
            history.append(dict(mono_ms=mono, page=bool(page), live=live, measured=measured,
                                estimated_kib=total, reserved_growth_kib=pending, host_growth_budget_mib=spare))
            if paced:
                history[-1]["paced"] = True
            del history[:-16]
        return
    family = re.fullmatch(
        r"guest family budget slotOk=([01]) focused=([01]) uiRoom=([01]) KiB=([0-9]{1,10}) "
        r"pendingKiB=([0-9]{1,8}) paired=([01])", event)
    if family:
        granted, focused, room, total, pending, paired = map(int, family.groups())
        if 0 < total <= 2147483647 and paired <= granted and pending <= DESKTOP_SLOTS * 320 * 1024:
            history = run.setdefault("family_budget_samples", [])
            history.append(dict(mono_ms=mono, slot_granted=bool(granted), focused=bool(focused),
                                ui_room=bool(room), estimated_kib=total, reserved_growth_kib=pending,
                                paired=bool(paired)))
            del history[:-16]
        return
    launch = re.fullmatch(
        r"guest launch pressure page=([01]) live=([0-9]{1,3}) measured=([0-9]{1,3}) "
        r"KiB=([0-9]{1,10}) pendingKiB=([0-9]{1,9}) surplusMiB=([0-9]{1,3})", event)
    if launch:
        page, live, measured, total, pending, spare = map(int, launch.groups())
        if (0 < live <= 512 and measured <= live and measured * 5 >= live * 4
                and 4096 * 1024 <= total <= 2147483647 and 0 < pending <= live * 320 * 1024 and spare < 640):
            # Rate-limited policy observations. Do not sum them or report
            # the reservation as physical usage or reclaimed memory.
            samples = run.setdefault("launch_pressure_snapshots", [])
            samples.append(dict(page=bool(page), live=live, measured=measured, estimated_kib=total,
                                reserved_growth_kib=pending, host_growth_budget_mib=spare))
            del samples[:-16]
        return
    loss = re.fullmatch(
        r"guest GUI loss pid=([1-9][0-9]{0,9}) requested=([01]) live=([0-9]{1,3}) "
        r"measured=([0-9]{1,3}) KiB=([0-9]{1,10}) departingKiB=([0-9]{1,10})", event)
    if loss:
        pid, requested, live, measured, total, departing = map(int, loss.groups())
        if (1 < pid <= 2147483647 and 0 < live <= 512 and measured <= live
                and 0 < total <= 2147483647 and departing <= total):
            # The source is a snapshot of the rolling process ledger.
            # An unobserved sender is not an OOM classification.
            samples = run.setdefault("gui_sigkill_snapshots", [])
            samples.append(dict(guest_pid=pid, guest_request_observed=bool(requested),
                                live=live, measured=measured, estimated_kib=total,
                                departing_estimated_kib=departing or None))
            del samples[:-16]
        return
    stall = re.fullmatch(r"guest stall pid=([1-9][0-9]{0,9}) minorPerSec=([1-9][0-9]{5,9})", event)
    if stall:
        pid, rate = map(int, stall.groups())
        if 1 < pid <= 2147483647 and 128000 <= rate <= 2147483647 and rate % 1000 == 0:
            stalls = run.setdefault("guest_main_stalls", [])
            stalls.append(dict(guest_pid=pid, process_minor_faults_per_second=rate))
            del stalls[:-16]
        return
    main = re.fullmatch(
        r"guest main pid=([1-9][0-9]{0,9}) tick=(6|20|40) seq=([0-9]{1,10}) pending=([01]) "
        r"mach=([01]) number=([0-9]{1,4}) attempts=([0-9]{1,10})", event)
    if main:
        values = tuple(map(int, main.groups()))
        if (values[0] < 2 or max(values) > 2147483647 or values[5] >= 1024
                or (not values[2] and any(values[3:6]))):
            return
        keys = ("guest_pid", "tick", "sequence", "pending", "mach", "number", "launch_attempts")
        snapshots = run.setdefault("guest_main_calls", [])
        snapshots.append(dict(zip(keys, values)))
        del snapshots[:-48]
        return
    checkpoint = re.fullmatch(
        r"guest checkpoint pid=([1-9][0-9]{0,9}) tick=(6|20|40) peak=([0-6]) high=([01]) "
        r"tcp=([0-9]{1,10}) reads=([0-9]{1,10}) mach=([0-9]{1,10}) "
        r"tcpFail=([0-9]{1,10}) pendingErr=([0-9]{1,10}) lockFail=([0-9]{1,10})", event)
    if checkpoint:
        values = tuple(map(int, checkpoint.groups()))
        if values[0] < 2 or max(values) > 2147483647 or (values[3] and not values[2]):
            return
        keys = ("guest_pid", "tick", "peak_equal_samples", "high_pc", "tcp_attempts", "data_reads",
                "mach_ready", "tcp_option_errors", "pending_errors", "lock_errors")
        checks = run.setdefault("guest_checkpoints", [])
        checks.append(dict(zip(keys, values)))
        del checks[:-48]
        return
    if event in ("guest apple push enabled=0", "guest apple push enabled=1"):
        run["apple_push_job_enabled"] = event.endswith("=1")
        return
    gate = re.fullmatch(r"guest account gate kind=([1-9]|10) slotOk=([01]) focused=([01]) live=([1-9][0-9]{0,2})", event)
    if gate:
        kind, granted, focused, live = map(int, gate.groups())
        if live <= DESKTOP_SLOTS:
            # The kernel logs only selected rejections. A slot does not imply exec or sign-in.
            service = ACCOUNT_SERVICES[kind - 1]
            counts = run.setdefault("account_gate_counts", {}).setdefault(service, dict(granted=0, denied=0))
            counts["granted" if granted else "denied"] += 1
            history = run.setdefault("account_gate_samples", [])
            history.append(dict(mono_ms=mono, service=service, slot_granted=bool(granted),
                                focused=bool(focused), live=live))
            del history[:-32]
        return
    if event in ("guest extended app services enabled=0", "guest extended app services enabled=1"):
        run["extended_app_services_enabled"] = event.endswith("=1")
        return
    if account := re.fullmatch(r"guest exec component=(" + ACCOUNT + ")", event):
        counts = run.setdefault("account_execs", {})
        counts[account[1]] = counts.get(account[1], 0) + 1
        return
    if fault := ACCOUNT_FAULT.fullmatch(event):
        pid, sig, code = map(int, fault.groups()[1:])
        if 1 < pid <= 2147483647 and 1 <= sig <= 64 and code <= 255:
            counts = run.setdefault("account_fault_reports", {}).setdefault(fault[1], {})
            key = f"signal_{sig}"
            counts[key] = counts.get(key, 0) + 1
        return
    if audio := re.fullmatch(r"guest exec component=(" + AUDIO + ")", event):
        counts = run.setdefault("audio_execs", {})
        counts[audio[1]] = counts.get(audio[1], 0) + 1
        return
    if wait := WAIT.fullmatch(event):
        component, status = wait[1], int(wait[2])
        if status > 65535:
            return
        run.setdefault("last_wait_status", {})[component] = status
        # Darwin wait status, distinct from the host's unencoded si_status.
        if status & 0xff == 0:
            key = f"guest_exit_{status >> 8}"
        elif status <= 255 and 1 <= (status & 0x7f) <= 31:
            key = f"guest_signal_{status & 0x7f}"
        else:
            key = "other_wait_status"
    elif lost := REAPER.fullmatch(event):
        source, kind, raw, component = lost.groups()
        value = int(raw)
        if source == "lost" and kind == "signal" and 1 <= value <= 64:
            key = f"host_signal_{value}"
            if value == 9:
                counts = run.setdefault("host_signal_9_by_component", {})
                counts[component] = counts.get(component, 0) + 1
        elif source == "reaped" and kind == "exit" and value <= 255:
            key = f"host_exit_{value}"
        else:
            return
    else:
        return
    counts = run.setdefault("process_outcomes", {}).setdefault(component, {})
    counts[key] = counts.get(key, 0) + 1
    return component


def host_events(lines):
    # The OS can deliver these on the *next* app start. Keep original PID and
    # time instead of attributing them to whichever session is now running.
    events = []
    for line in lines:
        event = re.fullmatch(
            r"[0-9]{1,16} host (APP_KILLED|APP_CRASH|APP_FREEZE|RESOURCE_OVERLIMIT) "
            r"(OomKiller|Memory Pressure|App Memory Deterioration|CPU Highload|CPU_EXT Highload|"
            r"IO Manage Control|Temperature Control|other) time pid reason rss pss "
            r"(-?[0-9]{1,16}) (-?[0-9]{1,10}) (-?[0-9]{1,16}) -?[0-9]{1,16} -?[0-9]{1,16}", line)
        if event:
            events.append(dict(event=event[1], category=event[2], time_ms=int(event[3]),
                               pid=int(event[4]), reason=int(event[5])))
    return events


def native_crashes(lines):
    # Keep old exports useful. The brief follows its watcher event, while
    # newer frame records carry the original timestamp themselves.
    records = {}
    previous = None
    for line in lines:
        _, _, event = line.partition(" ")
        brief = re.fullmatch(r"crash native pid tid signo code "
                             r"([1-9][0-9]{0,9}) ([1-9][0-9]{0,9}) ([1-9][0-9]?) (-?[0-9]{1,10})", event)
        if previous and brief and int(brief[1]) == previous["pid"]:
            pid, tid, signal, code = map(int, brief.groups())
            time = previous["time_ms"]
            records.setdefault((time, pid, tid), dict(time_ms=time, pid=pid, tid=tid,
                               signal=signal, code=code, frames=[]))
        previous = None
        if event.startswith("host APP_CRASH "):
            reported = host_events([line])
            if reported and reported[0]["time_ms"] > 0:
                previous = reported[0]
        frame = re.fullmatch(
            r"native crash frame (libiharmony(?:_gpu|_runtime|_speaker)?\.so|libmine_restore\.so|"
            r"libreims_vgpu\.so|libvulkan\.so|libnative_(?:window|buffer)\.so|libc\.so|vendor-gpu|other) "
            r"([1-9][0-9]{0,15}) ([1-9][0-9]{0,9}) ([1-9][0-9]{0,9}) ([0-7]) (-1|[0-9]{1,16})", event)
        if frame:
            time, pid, tid, index, pc = map(int, frame.groups()[1:])
            match = records.get((time, pid, tid))
            if match and -1 <= pc < 2**53 and (frame[1] == "other") == (pc == -1) and not any(
                    item["frame"] == index for item in match["frames"]):
                match["frames"].append(dict(frame=index, module=frame[1], pc=hex(pc) if pc >= 0 else None))
    return list(records.values())


def graphics_checks(lines):
    # The image manager can run this before the first launch or even import.
    checks = []
    for line in lines:
        match = re.fullmatch(r"([0-9]{1,16}) mono=[0-9]{1,16} vk12 "
                             r"(instance=-?[0-9]+|unavailable=vk[A-Za-z0-9]+|"
                             r"ceiling=1\.2|subgroupWidth=[0-9]{1,4}|missingFeature=[A-Za-z0-9]{1,64}|"
                             r"loader=[0-9]+\.[0-9]+\.[0-9]+|core13=[01] groupSize=[0-9]+,[0-9]+,[0-9]+|"
                             r"api=[0-9]+\.[0-9]+\.[0-9]+ driver=[0-9]+ workgroup=[0-9]+ attachments=[0-9]+|"
                             r"missing=VK_[A-Za-z0-9_]+|createDevice=-?[0-9]+|synchronization2=[01]|"
                             r"renderPass(?:Sync2)?Readback=[01]|call=vk[A-Za-z0-9]+ result=-?[0-9]+|"
                             r"bda=[01] timeline=[01] descriptors=[01] runtimeArray=[01] shaderInt64=[01])", line)
        if match:
            checks.append(dict(time_ms=int(match[1]), result=match[2]))
    return checks


def rotated_session(lines):
    """Capture observations before the first surviving launch or host marker.

    A long session can outlive both files. Do not invent its launch time,
    turn the first surviving sample into a desktop milestone, or associate
    a guest child PID with a delayed host kill.
    """
    result = None
    for line in lines:
        at, _, event = line.partition(" ")
        if not re.fullmatch(r"[0-9]{1,16}", at):
            continue
        if event.startswith(("host started ", "launch requested", "session running=0 ")):
            break
        sample = re.fullmatch(
            r"session running=1 pid=([1-9][0-9]{0,9}) exit=-?[0-9]{1,10} stage=([0-4]) "
            r"gpu=(idle|starting|failed|ready) direct=[01] frame=[01] elapsedSec=([0-9]{1,9}) "
            r"rssKiB=([0-9]{1,12}) presents=[0-9]{1,16}", event)
        if sample:
            pid, elapsed = int(sample[1]), int(sample[4])
            if result and (pid != result["child_pid"] or elapsed < result["elapsed_sec"]):
                break
            if not result:
                result = dict(child_pid=pid, first_sample_ms=int(at))
            result.update(last_sample_ms=int(at), elapsed_sec=elapsed, last_stage=int(sample[2]),
                          last_gpu=sample[3], host_rss_kib=int(sample[5]))
        if not result:
            continue
        if re.match(r"mono=[0-9]{1,16} child (start|exit) ", event):
            break
        if guest := re.fullmatch(r"mono=([0-9]{1,16}) (guest .+)", event):
            observe_process(result, guest[2], int(guest[1]))
        slots = re.fullmatch(r"mono=[0-9]{1,16} spawn pressure count=([0-9]{1,12}) limit=-?[0-9]+ "
                             r"live=[0-9]+ pending=[0-9]+ exited=[0-9]+ errno=-?[0-9]+ reason=slots", event)
        if slots:
            result["spawn_slots_observed"] = max(int(slots[1]), result.get("spawn_slots_observed", 0))
    return result


def reset_desktop(run):
    # A new WindowServer can display a login screen in the same child.
    # Keep launch-wide errors and resource counters, discard old GUI state.
    for key in tuple(run):
        if key in ("last_stage", "last_direct", "last_frame", "backdrop_install_failed_ms",
                   "finder_exec_ms", "desktop_stage_ms", "backdrop_exec_ms", "system_ui_exec_ms",
                   "login_anchored", "login_delayed", "login_anchor_ms", "window_server_exec_ms",
                   "_startup_sample", "_web_loss", "_web_deferred", "startup_unchanged_presents_sec",
                   "startup_no_frame_sec",
                   "_app_order", "_safari_mono", "after_safari_exec") or (
                key.startswith("dock_") and key.endswith("_ms")):
            del run[key]
    run["backdrop_ms"] = None


def observe_safari(run, event, mono, at):
    """Observations since the last Safari exec on this desktop, not ownership.

    WebKit can have several clients. An exec does not prove a process is
    still alive and an upload batch does not prove a page was presented.
    Only retain known components and monotonic offsets, never target URLs.
    """
    component = event.removeprefix("guest exec component=") if event.startswith("guest exec component=") else ""
    if component in ("Terminal", "System Settings", "WeChat"):
        order = run.setdefault("_app_order", [])
        if component not in order:
            order.append(component)
    if component == "Safari":
        run["_safari_mono"] = mono
        run["after_safari_exec"] = dict(time_ms=at, prior_app_execs=run.get("_app_order", []).copy())
    start = run.get("_safari_mono")
    if start is None or mono < start:
        return
    window = run["after_safari_exec"]
    delta = mono - start
    window["observed_ms"] = max(delta, window.get("observed_ms", 0))
    if component in ("com.apple.WebKit.Networking", "com.apple.WebKit.GPU",
                     "com.apple.WebKit.WebContent", "VTDecoderXPCService"):
        entry = window.setdefault("execs", {}).setdefault(component, dict(count=0, first_ms=delta))
        entry.update(count=entry["count"] + 1, last_ms=delta)
    return window


class WebPressure:
    """Track fully measured, over-budget WebKit samples with spare slots.

    An interval changes on a client switch. Legacy samples have no such
    discriminator. Neither format identifies an individual launchd job.
    """
    def __init__(self):
        self.workers = self.pages = self.series = self.interval = None

    def observe(self, run, mono, event, workers, web, overlap):
        previous, pages = self.workers, self.pages
        self.workers = self.pages = None
        if workers:
            live, measured, total, largest, gap = map(int, workers.groups()[:5])
            interval = workers[6]
            if (live == measured and not gap and largest <= total <= largest * live
                    and (not live or largest > 0)):
                if previous or pages or interval != self.interval:
                    self.series = None
                self.interval = interval
                self.workers = mono, live, total, largest
                return
        elif web and previous:
            stamp, count, total, largest = previous
            overlap_count, live, measured, kib, room, delay, navigation = map(int, web.groups())
            if (0 <= mono - stamp <= 10 and live == measured and live >= count and kib >= total
                    and live and room):
                sample = dict(estimated_kib=kib, workers=count, workers_kib=total, largest_kib=largest)
                if delay and not navigation and count >= 2 and overlap_count == count:
                    self.pages = mono, sample
                    return
                if not delay and self.series:
                    _, end, series = self.series
                    if 0 <= mono - end <= 15000 and run.get("longest_web_pressure") is series:
                        series["next_undelayed"] = dict(gap_ms=mono - end, **sample)
        elif overlap and pages:
            stamp, sample = pages
            eligible, nav, queue = map(int, overlap.groups())
            if (0 <= mono - stamp <= 10 and not eligible and nav > 0
                    and queue <= nav <= sample["estimated_kib"]):
                if self.series and 0 <= stamp - self.series[1] <= 15000:
                    start, _, series = self.series
                else:
                    start, series = stamp, dict(samples=0, over_queue_limit=0,
                                                client_interval_known=self.interval is not None)
                series.update(samples=series["samples"] + 1, span_ms=stamp - start,
                              over_queue_limit=series["over_queue_limit"] + int(queue > 0),
                              last=dict(navigation_excess_kib=nav, queue_excess_kib=queue, **sample))
                self.series = start, stamp, series
                if series["span_ms"] > run.get("longest_web_pressure", {}).get("span_ms", 0):
                    run["longest_web_pressure"] = series
                return
        elif not (previous or pages or event.startswith(("web ", "child start ", "guest exec component=Safari",
                  "guest exec component=WindowServer", "guest exit component=WindowServer ",
                  "guest exec component=com.apple.WebKit.WebContent"))):
            return
        self.series = None


class WebRequests:
    """Correlate only a single boot's numbered launchd requests and guest PIDs."""
    def __init__(self):
        self.requests = {}
        self.forks = {}
        self.queue = {}
        self.entries = {}
        self.exits = {}

    def observe(self, event, mono):
        request = re.fullmatch(r"web request id=([1-9]\d{0,9}) ageMs=(\d{1,10}) reserveMiB=(\d{1,3}) recent=[01]", event)
        if request and int(request[3]) <= 640:
            key, age = int(request[1]), int(request[2])
            self.requests.setdefault(key, []).append((mono, age))
            return
        fork = re.fullmatch(r"web fork id=([1-9]\d{0,9}) pid=([1-9]\d{0,9})", event)
        if fork and int(fork[2]) > 1:
            self.forks.setdefault(int(fork[1]), []).append(int(fork[2]))
            return
        queue = re.fullmatch(r"web queue pid=([1-9]\d{0,9}) depth=([123])", event)
        if queue and int(queue[1]) > 1:
            self.queue.setdefault(int(queue[1]), []).append((mono, int(queue[2])))
            return
        enter = re.fullmatch(r"web enter pid=([1-9]\d{0,9})", event)
        if enter:
            self.entries.setdefault(int(enter[1]), []).append(mono)
            return
        end = re.fullmatch(r"guest exit component=com\.apple\.WebKit\.WebContent pid=([1-9]\d{0,9}) status=256", event)
        if end:
            self.exits.setdefault(int(end[1]), []).append(mono)

    def finish(self, run):
        if not self.requests:
            return
        # Logs from multiple writers can arrive out of order. Never attach
        # an exit to the nearest exec; omit ambiguous or incomplete joins.
        repeated = set()
        seen = set()
        for pids in self.forks.values():
            for pid in pids:
                if pid in seen:
                    repeated.add(pid)
                seen.add(pid)
        matched = []
        queued_only = []
        for key, attempts in self.requests.items():
            pids = self.forks.get(key, [])
            if len(pids) != 1 or pids[0] in repeated:
                continue
            pid = pids[0]
            entries = self.entries.get(pid, [])
            at, age = max(attempts)
            queued = self.queue.get(pid, [])
            if not entries and len(queued) == 1 and queued[0][0] >= at:
                # Do not infer a timeout from a missing exec or the nearest
                # anonymous expiry. Require the same launchd job's exit.
                queued_only.append(dict(id=key, pid=pid, attempts=len(attempts),
                                        request_to_entry_ms=None, queue_depth=queued[0][1],
                                        request_to_queue_ms=age + queued[0][0] - at))
            if len(entries) != 1 or entries[0] < at:
                continue
            row = dict(id=key, pid=pid, attempts=len(attempts), age_ms=age,
                       request_to_entry_ms=age + entries[0] - at)
            if len(queued) == 1 and at <= queued[0][0] <= entries[0]:
                row["queue_depth"] = queued[0][1]
            exits = self.exits.get(pid, [])
            if len(exits) == 1 and exits[0] >= entries[0]:
                row["exit_one_after_entry_ms"] = exits[0] - entries[0]
            matched.append(row)
        run["web_requests"] = dict(observed=len(self.requests), matched=matched,
                                   retried=sum(r["age_ms"] > 0 for r in matched))
        if queued_only:
            run["web_requests"]["queued_without_entry"] = queued_only


def summarize(lines):
    runs = []
    current = None
    host_limits = None
    host_pid = None
    display_requested = None
    pending = {}
    for line in lines:
        at, _, event = line.partition(" ")
        if not at.isdecimal() or len(at) > 16:
            continue
        if event.startswith("host started "):
            current = None
            host_limits = None
            host_pid = display_requested = None
        pid_record = re.fullmatch(r"host process pid ([1-9][0-9]{0,9})", event)
        if pid_record:
            host_pid = int(pid_record[1])
        # EntryAbility reports the host's limits before the first launch.
        # Unknown or unbounded values never become a package memory budget.
        limits = re.fullmatch(r"host limits rssKiB vssKiB jsHeapKiB "
                              r"(-1|[0-9]{1,16}) (-1|[0-9]{1,16}) (-1|[0-9]{1,16})", event)
        if limits and current is None:
            host_limits = {key: value if 0 < value < 2**53 else None
                           for key, value in zip(("rss", "vss", "js_heap"), map(int, limits.groups()))}
        if event == "launch requested":
            pressure_series = WebPressure()
            web_requests = WebRequests()
            current = {"start_ms": int(at), "backdrop_ms": None, "faults": 0,
                       "readbacks": 0, "slow_creates": 0, "failed_creates": 0,
                       "longest_create_us": None, "writer_wait_ms": None}
            runs.append(current)
            current["_web_requests"] = web_requests
            if host_limits:
                current["host_limits_kib"] = host_limits.copy()
            if host_pid:
                current["host_pid"] = host_pid
            if display_requested:
                current["display_requested"] = display_requested
            pending.clear()
        if current is None:
            continue
        if event == "snapshot":
            continue
        if not event.startswith("mono="):
            if requested := re.fullmatch(r"launch compatibility ([01])", event):
                current["compat_requested"] = requested[1] == "1"
            if frames := re.fullmatch(r"boot readbacks ([1-9][0-9]{0,8})", event):
                # Includes completed PixelMaps from the whole launch, even
                # if login recovered in a second guest. Not native swaps.
                current["boot_readbacks"] = int(frames[1])
            hint = re.fullmatch(r"app manager memory MB ([1-9][0-9]{0,8})", event)
            if hint:
                current.setdefault("app_manager_memory_mb", int(hint[1]))
            memory = re.fullmatch(r"system memory totalKiB availableKiB freeKiB "
                                  r"([0-9]{1,12}) ([0-9]{1,12}) [0-9]{1,12}", event)
            if memory and 0 <= int(memory[2]) <= int(memory[1]) and int(memory[1]):
                available = int(memory[2])
                current.setdefault("system_total_kib", int(memory[1]))
                current.setdefault("first_available_kib", available)
                current["min_available_kib"] = min(available, current.get("min_available_kib", available))
            state = re.match(r"session running=([01]) pid=(-?[0-9]{1,10}) exit=(-?[0-9]{1,10}) "
                             r"stage=([0-4]) gpu=(idle|starting|failed|ready) ", event)
            if state:
                running, pid, exit_code, stage, gpu = state.groups()
                current.update(last_stage=int(stage), last_gpu=gpu)
                if (running == "1" and stage == "4" and int(at) >= current["start_ms"]
                        and not current.get("window_server_down")):
                    current.setdefault("desktop_stage_ms", int(at) - current["start_ms"])
                panel = re.search(r" direct=([01]) frame=([01])(?: |$)", event)
                if panel:
                    current.update(last_direct=panel[1] == "1", last_frame=panel[2] == "1")
                # A first present may still show a blank panel. Measure the
                # longest *observed* plateau before the desktop, using the
                # session's elapsed time rather than the device wall clock.
                sample = re.search(r" elapsedSec=([0-9]{1,9}) rssKiB=([0-9]{1,12}) presents=([0-9]{1,16})$", event)
                if sample and running == "1" and int(sample[2]):
                    current["host_rss_peak_kib"] = max(int(sample[2]), current.get("host_rss_peak_kib", 0))
                previous = current.pop("_startup_sample", None)
                if (sample and running == "1" and int(pid) > 0 and stage == "3" and gpu == "ready"
                        and panel and (panel[2] == "0" or int(sample[3]) > 0)
                        and not current.get("window_server_down") and "desktop_stage_ms" not in current):
                    # The native counter is cumulative across child restarts.
                    # A nonzero count alone does not establish a first frame.
                    elapsed = int(sample[1])
                    count = int(sample[3]) if panel[2] == "1" else None
                    metric = "startup_no_frame_sec" if count is None else "startup_unchanged_presents_sec"
                    start = elapsed
                    if previous and previous[:2] == (pid, count) and elapsed >= previous[2]:
                        start = previous[3]
                        current[metric] = max(elapsed - start, current.get(metric, 0))
                    current["_startup_sample"] = (pid, count, elapsed, start)
            if state and running == "0":
                current["exit"] = int(exit_code)
                current = None
            elif event.startswith("session running=0 "):
                current = None
            elif event.startswith("memory level forwarded "):
                current["memory_notifications"] = current.get("memory_notifications", 0) + 1
            continue
        clock, _, event = event.partition(" ")
        if not clock[5:].isdecimal() or len(clock) > 21:
            continue
        mono = int(clock[5:])
        if display := re.fullmatch(r"gpu boot compat=([01]) small=([01]) readback=([01])", event):
            current["boot_display"] = dict(compatibility=display[1] == "1",
                                           width=1536 if display[2] == "1" else 1920,
                                           readback=display[3] == "1")
        elif event == "gpu display restart required":
            current["requires_host_restart"] = True
        elif event == "compat login armed":
            current["compat_login_recovery"] = True
        elif event == "first login finder":
            current["first_login_marker_cleared"] = True
        if event.startswith(("web ", "guest exit component=com.apple.WebKit.WebContent ")):
            web_requests.observe(event, mono)
        swap = re.fullmatch(r"system swap totalKiB=([0-9]{1,12}) freeKiB=([0-9]{1,12})", event)
        if swap and int(swap[2]) <= int(swap[1]):
            total, free = map(int, swap.groups())
            current["last_system_swap"] = dict(time_ms=int(at), total_kib=total, free_kib=free)
            current["system_swap_used_peak_kib"] = max(total-free, current.get("system_swap_used_peak_kib", 0))
        view = re.fullmatch(r"memory view physicalKiB=([1-9][0-9]{0,11}) guestKiB=([1-9][0-9]{0,11})", event)
        if view and int(view[2]) <= int(view[1]):
            current["guest_visible_kib"] = int(view[2])
        safari = observe_safari(current, event, mono, int(at))
        if event == "surface trial capacityKiB=786432":
            current["surface_trial_capacity_kib"] = 768 * 1024
            continue
        pool_limit = current.get("surface_trial_capacity_kib", 512 * 1024)
        creates = re.fullmatch(r"surface creates noRoom=(\d{1,10}) noPool=(\d{1,10}) noSlot=(\d{1,10}) "
                               r"noClient=(\d{1,10}) noMapping=(\d{1,10})", event)
        if creates:
            # Per-boot cumulative counters, never sum consecutive reports.
            room, pool, slot, client, mapping = map(int, creates.groups())
            if max(room, pool, slot, client, mapping) <= 2147483647:
                current["last_surface_creates"] = dict(time_ms=int(at), file_no_room=room, file_no_pool=pool,
                    failed_slot=slot, failed_client=client, failed_mapping=mapping)
            continue
        surfaces = re.fullmatch(r"surface pool slots=(\d{1,6}) allocatedKiB=(\d{1,6}) "
                                r"pid=(\d{1,10}) topKiB=(\d{1,6})", event)
        if surfaces:
            slots, allocated, pid, top = map(int, surfaces.groups())
            if (slots and 0 < allocated <= pool_limit and top <= allocated and
                    (1 < pid <= 2147483647 if top else pid == 0)):
                current["last_surface_pool"] = dict(time_ms=int(at), slots=slots, allocated_kib=allocated,
                                                    guest_pid=pid, top_kib=top)
                current["surface_peak_kib"] = max(allocated, current.get("surface_peak_kib", 0))
            continue
        hint = re.fullmatch(r"surface pressure pid=(\d{1,10}) soleKiB=(\d{1,6}) activeKiB=(\d{1,6}) "
                            r"subscribed=([01]) warned=([01])", event)
        if hint:
            pid, sole, active, subscriber, warned = map(int, hint.groups())
            if (1 < pid <= 2147483647 and 128 * 1024 <= sole <= active <= pool_limit and
                    warned <= subscriber and (not warned or active >= 384 * 1024 or
                                               (sole >= 224 * 1024 and sole >= active - active // 4))):
                sample = dict(time_ms=int(at), guest_pid=pid, sole_kib=sole, active_kib=active,
                              subscribed=bool(subscriber), warned=bool(warned))
                current["last_surface_pressure"] = sample
                current["surface_warnings"] = current.get("surface_warnings", 0) + warned
                if warned:
                    current["last_surface_warning"] = sample
            continue
        trial = re.fullmatch(r"launchd trial=(control|desktop|notifications|bridge|session|setup)", event)
        if trial:
            current["launchd_trial"] = trial[1]
        pressure = re.fullmatch(r"spawn pressure count=([0-9]+) limit=-?[0-9]+ live=-?[0-9]+ "
                                r"pending=-?[0-9]+ exited=-?[0-9]+ errno=-?[0-9]+ reason=(slots|task|fork)", event)
        if pressure:
            # These are sampled cumulative counters per failure class, not
            # individual launchd attempts. Never sum the samples.
            key = "spawn_" + pressure[2] + "_observed"
            current[key] = max(current.get(key, 0), int(pressure[1]))
        if event.startswith("INFO reims_vgpu::startup: "):
            info = event.removeprefix("INFO reims_vgpu::startup: ")
            if re.fullmatch(r"devices=[0-9]+|api=[0-9.]+ driver=[0-9]+|deviceReady=1|test ceiling=Vulkan1\.2|"
                            r"error=(loader|runtime|noDevice)|call=vk[A-Za-z0-9]+ result=-?[0-9]+|"
                            r"missing=[A-Za-z0-9_.\[\]]+( value=[0-9]+ required=[0-9]+)?|"
                            r"legacy synchronization2=[01] subgroupWidth=[0-9]{1,4}|"
                            r"profile dynamicRendering=[01] dynamicState=[01] nullDescriptor=[01] "
                            r"robustImageAccess=[01] robustImageAccess2=[01]|"
                            r"profile=(core13|extensions12) rendering=(dynamic|renderPass) state=(dynamic|static)", info):
                current.setdefault("vulkan", []).append(info)
        gpu = re.fullmatch(r"gpu init state=(ready|failed|timeout)", event)
        if gpu:
            current["gpu_init"] = gpu[1]
        display = re.fullmatch(r"gpu display requested=(direct|readback|offscreen)", event)
        if display:
            display_requested = display[1]
            current["display_requested"] = display_requested
        warmup = re.fullmatch(r"desktop web warmup suppressed=([01])", event)
        if warmup:
            current["web_warmup_suppressed"] = warmup[1] == "1"
        profile = re.fullmatch(r"video decoder profile verified=([01])", event)
        if profile:
            current["decoder_profile_verified"] = profile[1] == "1"
        if event == "guest exec component=VTDecoderXPCService":
            current["decoder_starts"] = current.get("decoder_starts", 0) + 1
        if event.startswith("guest fault component=VTDecoderXPCService "):
            current["decoder_faults"] = current.get("decoder_faults", 0) + 1
        batch = re.fullmatch(r"OHOS panel nv12 samples=120 sparse=([0-9]{1,3})", event)
        if batch and int(batch[1]) <= 120:
            current["nv12_sampled_uploads"] = current.get("nv12_sampled_uploads", 0) + 120
            current["nv12_sparse_uploads"] = current.get("nv12_sparse_uploads", 0) + int(batch[1])
            if safari:
                safari.setdefault("first_nv12_batch_ms", mono - current["_safari_mono"])
        # Both events use the same guest footprint estimate. Keep the sample's
        # own timestamp: a host kill can be reported on a later app launch.
        fields = r"live=(\d{1,5}) measured=(\d{1,5}) estimatedKiB=(\d{1,12}) "
        cooldown = re.fullmatch(r"web cooldown seconds=(4|8|16) workerKiB=([0-9]{1,10})", event)
        headroom = re.fullmatch(r"web headroom shortKiB=([0-9]{1,10})", event)
        hold = re.fullmatch(r"web backlog hold ageMs=([0-9]{1,10}) lossMs=([0-9]{1,6})", event)
        if cooldown:
            current["web_cooldowns"] = current.get("web_cooldowns", 0) + 1
            current["last_web_cooldown"] = dict(time_ms=int(at), seconds=int(cooldown[1]),
                                                worker_kib=int(cooldown[2]))
            current["_web_loss"] = mono
        if event == "guest exec component=com.apple.WebKit.WebContent":
            # A new exec can belong to any page or browser. Only report the
            # observed gap. It cannot establish recovery of the lost tab.
            loss = current.pop("_web_loss", None)
            if loss is not None and mono >= loss:
                gap = mono - loss
                current["web_next_exec_max_gap_ms"] = max(gap, current.get("web_next_exec_max_gap_ms", 0))
        if headroom:
            current["web_headroom_samples"] = current.get("web_headroom_samples", 0) + 1
            current["last_web_shortfall_kib"] = int(headroom[1])
        fork = re.fullmatch(r"web recovery fork lossMs=([2-5][0-9]{4})", event)
        if fork:
            # This is the admission time on a successful fork, not an exec or a rendered tab.
            current["web_recovery_forks"] = current.get("web_recovery_forks", 0) + 1
            current["last_web_recovery_admission_ms"] = int(fork[1])
        if hold:
            current["web_hold_samples"] = current.get("web_hold_samples", 0) + 1
            current["last_web_hold"] = dict(time_ms=int(at), age_ms=int(hold[1]), loss_ms=int(hold[2]))
        if event == "web backlog release":
            current["web_backlog_releases"] = current.get("web_backlog_releases", 0) + 1
        if re.fullmatch(r"web (?:xpc)?proxy (?:queued|expired)", event):
            key = "web_proxy_queued" if event.endswith("queued") else "web_proxy_expired"
            current[key] = current.get(key, 0) + 1
        wait = re.fullmatch(r"web wait pid=(\d{1,10}) code=([1-8]) ms=(\d{4}) workers=(\d{1,3}) "
                            r"settled=(\d{1,3}) live=(\d{1,3}) measured=(\d{1,3}) reserveMiB=(\d{1,3}) "
                            r"totalKiB=(\d{1,10}) sumKiB=(\d{1,10}) peakKiB=(\d{1,10})", event)
        if wait:
            pid, code, elapsed, count, settled, live, measured, reserve, total, pool, peak = map(int, wait.groups())
            if (1 < pid <= 2147483647 and elapsed >= 3000 and settled <= count <= live <= 512
                    and settled <= measured <= live and reserve <= 640 and peak <= pool <= total <= 2147483647):
                reason = ("pressure", "identity_or_time", "pacing", "focus", "workers", "sample",
                          "budget", "ownership_or_age")[code-1]
                current.setdefault("web_wait_samples", []).append(dict(
                    pid=pid, reason=reason, elapsed_ms=elapsed, workers=count, settled=settled,
                    live=live, measured=measured, reserve_mib=reserve, estimated_kib=total,
                    workers_kib=pool, peak_kib=peak))
        released = re.fullmatch(r"web (?:xpc)?proxy released waitMs=([0-9]{1,4})", event)
        if released:
            current["web_proxy_released"] = current.get("web_proxy_released", 0) + 1
            current["last_web_proxy_wait_ms"] = int(released[1])
        # Optional accounting and eligibility records sit between workers
        # and the matching budget. Never treat the potential shared portion
        # as freed memory or subtract it from the raw pressure series.
        demand = re.fullmatch(r"web demand workers=(\d{1,3}) reserveMiB=(\d{1,3}) retry=([01])", event)
        if demand and 2 <= int(demand[1]) < 196 and 128 <= int(demand[2]) <= 640:
            current["last_web_demand"] = dict(time_ms=int(at), workers=int(demand[1]),
                                              reserve_mib=int(demand[2]), retry=demand[3] == "1")
            current["web_demand_candidates"] = current.get("web_demand_candidates", 0) + 1
            continue
        pair = re.fullmatch(r"web pair reserveMiB=(\d{1,3}) largestKiB=(\d{1,10}) candidate=([01])", event)
        if pair:
            reserve, largest, candidate = map(int, pair.groups())
            if (reserve <= 640 and 128 * 1024 < largest <= 2147483647
                    and (not candidate or largest <= reserve * 1024)):
                current["last_web_pair"] = dict(time_ms=int(at), reserve_mib=reserve,
                                                largest_kib=largest, candidate=bool(candidate))
                current["web_pair_samples"] = current.get("web_pair_samples", 0) + 1
                current["web_pair_candidates"] = current.get("web_pair_candidates", 0) + candidate
                continue
        review = re.fullmatch(r"guest swap live=(\d{1,3}) measured=(\d{1,3}) checked=(\d{1,3}) "
                              r"sharing=(\d{1,3}) swapKiB=(\d{1,10}) sharedKiB=(\d{1,10})", event)
        if review:
            live, measured, checked, sharing, swap, shared = map(int, review.groups())
            if (0 < live <= DESKTOP_SLOTS and live >= measured >= checked >= sharing
                    and shared <= swap <= 2147483647 and shared <= 4096 * sharing
                    and bool(sharing) == bool(shared)):
                current["last_swap_review"] = dict(time_ms=int(at), live=live, measured=measured,
                                                   checked=checked, sharing=sharing, swap_kib=swap,
                                                   shared_kib=shared)
                current["swap_review_samples"] = current.get("swap_review_samples", 0) + 1
                continue
        candidate = re.fullmatch(r"web swap candidate totalKiB=(\d{1,10}) sharedKiB=(\d{1,10}) "
                                 r"usedKiB=(\d{1,10})", event)
        if candidate:
            total, shared, used = map(int, candidate.groups())
            if 0 < used <= 128 * 1024 and 4 * used <= shared <= total <= 2147483647:
                current["last_swap_candidate"] = dict(time_ms=int(at), total_kib=total, shared_kib=shared,
                                                      used_kib=used, adjusted_kib=total-used)
                current["web_swap_candidates"] = current.get("web_swap_candidates", 0) + 1
                continue
        accounting = re.fullmatch(r"web accounting totalKiB=(\d{1,10}) sharedSwapKiB=(\d{1,10})", event)
        if accounting:
            total, shared = map(int, accounting.groups())
            if 0 < total <= 2147483647 and shared <= total:
                current["last_web_accounting"] = dict(time_ms=int(at), total_kib=total, shared_swap_kib=shared)
                current["web_shared_swap_peak_kib"] = max(current.get("web_shared_swap_peak_kib", 0), shared)
                continue
        # It is an eligibility check, not proof of a launch or a loaded page.
        interactive = re.fullmatch(r"web interactive focus=([01]) current=([01]) new=([01]) candidate=([01])", event)
        if interactive and (interactive[4] == "0" or interactive.groups()[:2] == ("1", "1")):
            current["web_interactive_samples"] = current.get("web_interactive_samples", 0) + 1
            if interactive[4] == "1":
                current["web_interactive_candidates"] = current.get("web_interactive_candidates", 0) + 1
                if interactive[3] == "0":
                    current["web_retry_candidates"] = current.get("web_retry_candidates", 0) + 1
            continue
        # Subset of the guest estimate. A live worker can be a cached page.
        workers = re.fullmatch(r"web workers live=(\d{1,5}) measured=(\d{1,5}) sumKiB=(\d{1,10}) "
                               r"largestKiB=(\d{1,10}) residualKiB=(\d{1,10})(?: interval=([1-9][0-9]{0,9}))?", event)
        if workers:
            live, measured, total, largest, gap = map(int, workers.groups()[:5])
            if (live >= measured and total >= largest and (measured or not total)
                    and (not gap or (live and measured == live))):
                current["last_web_workers"] = dict(time_ms=int(at), live=live, measured=measured,
                                                   sum_kib=total, largest_kib=largest, residual_kib=gap)
                current["web_workers_peak_kib"] = max(current.get("web_workers_peak_kib", 0), total)
                if gap:
                    current["web_survivor_holds"] = current.get("web_survivor_holds", 0) + 1
        # Eligibility precedes slot allocation. A proxy can still fail to start.
        # Older logs abbreviated the launchd executable xpcproxy to proxy.
        overlap = re.fullmatch(r"web overlap (?:xpc)?proxyEligible=([01]) navExcessKiB=([0-9]{1,10}) "
                               r"queueExcessKiB=([0-9]{1,10})", event)
        if overlap:
            eligible, nav, queue = map(int, overlap.groups())
            if nav >= queue and not (eligible and queue):
                current["last_web_overlap"] = dict(time_ms=int(at), proxy_eligible=bool(eligible),
                                                   navigation_excess_kib=nav, queue_excess_kib=queue)
                key = ("web_proxy_eligible_samples" if eligible else
                       "web_over_both_limits_samples" if queue else "web_other_hold_samples")
                current[key] = current.get(key, 0) + 1
        web = re.fullmatch(r"web pages=([0-9]{1,5}) " + fields + r"room=([01]) delay=([01]) navigation=([01])", event)
        pressure_series.observe(current, mono, event, workers, web, overlap)
        reaper = re.fullmatch(r"guest subreaper errno=(\d{1,4})", event)
        if reaper and int(reaper[1]) < 4096:
            current["subreaper_errno"] = int(reaper[1])
        orphan = re.fullmatch(r"guest orphan reaped pid=([1-9]\d{0,9}) host=([1-9]\d{0,9})", event)
        if orphan:
            pid, host = map(int, orphan.groups())
            if 1 < min(pid, host) and max(pid, host) <= 2147483647:
                current["last_orphan_reaped"] = dict(time_ms=int(at), guest_pid=pid, host_pid=host)
        loan = re.fullmatch(r"guest provider loan slotOk=([01]) focused=([01]) uiRoom=([01]) budget=([01])", event)
        if loan:
            ok, focused, room, budget = map(int, loan.groups())
            current["last_provider_loan"] = dict(time_ms=int(at), slot_granted=bool(ok),
                focused=bool(focused), ui_room=bool(room), budget_fits=bool(budget))
        ui = re.fullmatch(r"guest ui kind=([1-9]|1[0-4]) slotOk=([01]) denied=(\d{1,10}) bound=([01]) "
                          r"live=(\d{1,3}) measured=(\d{1,3}) spareMiB=(\d{1,3})", event)
        if ui:
            kind, ok, denied, bound, live, measured, spare = map(int, ui.groups())
            if (0 < live <= DESKTOP_SLOTS and measured <= live and spare <= 640 and
                    denied <= 2147483647 and (ok or denied)):
                name = UI_SERVICES[kind-1]
                current.setdefault("ui_service_slots", {})[name] = dict(
                    time_ms=int(at), slot_granted=bool(ok), denials=denied, bound=bool(bound),
                    live=live, measured=measured, spare_mib=spare)
        socket_slot = re.fullmatch(r"guest socket child=([01]) slotOk=([01]) live=(\d{1,3}) "
                                   r"measured=(\d{1,3}) spareMiB=(\d{1,3})", event)
        if socket_slot:
            child, ok, live, measured, spare = map(int, socket_slot.groups())
            if 0 < live <= DESKTOP_SLOTS and measured <= live and spare <= 640:
                # These are separate decisions, not proof of exec or a successful check.
                role = "checker" if child else "daemon"
                current.setdefault("socket_service_slots", {})[role] = dict(
                    time_ms=int(at), slot_granted=bool(ok), live=live, measured=measured, spare_mib=spare)
        gap = re.fullmatch(r"guest budget gap pid=([1-9]\d{0,9}) host=(\d{1,10}) code=([1-6]) missing=([1-9]\d{0,2})", event)
        if gap:
            pid, host, code, missing = map(int, gap.groups())
            if missing <= DESKTOP_SLOTS and max(pid, host) <= 2147483647 and (code == 1) == (host == 0):
                reason = ("binding", "birth", "empty", "identity", "future", "expired")[code-1]
                current["last_budget_gap"] = dict(time_ms=int(at), guest_pid=pid, host_pid=host,
                                                  reason=reason, missing=missing)
        budget = re.fullmatch(r"guest budget " + fields + r"reserveMiB=[0-9]+", event)
        if web or budget:
            live, measured, kib = map(int, web.groups()[1:4] if web else budget.groups())
            if measured <= live:
                current["guest_estimate_max_kib"] = max(kib, current.get("guest_estimate_max_kib", 0))
                current["last_guest_sample"] = dict(time_ms=int(at), live=live, measured=measured,
                                                    estimated_kib=kib, source="web" if web else "budget")
                if web and safari and live:
                    safari.setdefault("first_web_sample", dict(offset_ms=mono - current["_safari_mono"],
                                      live=live, measured=measured, estimated_kib=kib))
        if web:
            delay, navigation = web[6], web[7]
            for name, value in (("web_deferrals", delay), ("web_navigation_attempts", navigation)):
                current[name] = current.get(name, 0) + int(value)
            # Launchd can retry more than one label. This measures a run of
            # deferred samples, never the age of an individual navigation.
            previous = current.pop("_web_deferred", None)
            if delay == "1" and navigation == "0" and measured <= live:
                start = previous[0] if previous and 0 <= mono - previous[1] <= 15000 else mono
                current["_web_deferred"] = (start, mono)
                current["web_deferral_span_ms"] = max(current.get("web_deferral_span_ms", 0), mono - start)
        if event.startswith("child start "):
            pending.clear()
            current.pop("_web_deferred", None)
            reset_desktop(current)
            current.pop("window_server_down", None)
            current.pop("last_guest_sample", None)
            current.pop("library_page_samples", None)
            current.pop("guest_ram_tier", None)
            current.pop("overflow_starts", None)
            current.pop("last_budget_gap", None)
            current.pop("ui_service_slots", None)
            current.pop("account_gate_counts", None)
            current.pop("account_gate_samples", None)
            current.pop("idle_pageout_requested", None)
            current.pop("idle_pageout_enabled", None)
            current.pop("idle_check_samples", None)
            current.pop("idle_paging_samples", None)
            current.pop("queued_agent_samples", None)
            current.pop("last_provider_loan", None)
            current.pop("socket_service_slots", None)
            current.pop("last_delayed_proxy", None)
            for key in tuple(current):
                if key.startswith("spawn_") and key.endswith("_observed"):
                    del current[key]
        if observe_process(current, event, mono) == "WindowServer":
            reset_desktop(current)
            pending.clear()
            current["window_server_down"] = True
        if event == "guest exec component=WindowServer":
            if current.pop("window_server_down", False) or "window_server_exec_ms" in current:
                current["window_server_restarts"] = current.get("window_server_restarts", 0) + 1
                reset_desktop(current)
                pending.clear()
            current["window_server_exec_ms"] = int(at) - current["start_ms"]
        if event.startswith("guest fault component=WindowServer "):
            current["window_server_faults"] = current.get("window_server_faults", 0) + 1
        if event == "guest exec component=iconservicesagent":
            current["icon_agent_starts"] = current.get("icon_agent_starts", 0) + 1
        if event.startswith("guest fault component=iconservicesagent "):
            current["icon_agent_faults"] = current.get("icon_agent_faults", 0) + 1
        proxy = re.fullmatch(r"guest proxy pid=(\d{1,10}) host=(\d{1,10}) step=([1-5]) holds=(\d{1,3}) ms=(\d{1,10})", event)
        if proxy:
            child, host, step, holds, delay = map(int, proxy.groups())
            if min(child, host) > 1 and max(child, host, delay) <= 2147483647 and holds <= 255 and delay >= 3000:
                current["last_delayed_proxy"] = dict(time_ms=int(at), guest_pid=child, host_pid=host,
                                                     step=step, holds=holds, delay_ms=delay)
        if event == "window handoff restarting" and int(at) >= current["start_ms"]:
            current["window_restart_ms"] = int(at) - current["start_ms"]
            if "last_delayed_proxy" in current:
                current["last_proxy_before_restart"] = current["last_delayed_proxy"]
        if event == "window handoff restart failed":
            current["window_restart_failed"] = True
        if event == "first login armed":
            current["first_login"] = True
        if event == "first login restarting" and int(at) >= current["start_ms"]:
            current["first_login_restart_ms"] = int(at) - current["start_ms"]
        if event == "first login restart failed":
            current["first_login_restart_failed"] = True
        login = re.fullmatch(r"guest login anchored=([01]) delayed=([01])", event)
        if login:
            current.update(login_anchored=login[1] == "1", login_delayed=login[2] == "1")
            if login[1] == "1" and int(at) >= current["start_ms"]:
                current.setdefault("login_anchor_ms", int(at) - current["start_ms"])
        marker = {"guest exec component=Dock": "dock_exec_ms",
                  "guest exec component=mine-desktop-backdrop": "backdrop_exec_ms",
                  "guest exec component=Finder": "finder_exec_ms",
                  "guest exec component=SystemUIServer": "system_ui_exec_ms",
                  "desktop backdrop ready": "backdrop_ms",
                  "desktop backdrop install_failed": "backdrop_install_failed_ms"}.get(event)
        dock = re.fullmatch(r"desktop dock (waiting|window|overlay|custom|requested|accepted|failed)", event)
        if dock:
            marker = f"dock_{dock[1]}_ms"
        if marker and current.get(marker) is None:
            delta = int(at) - current["start_ms"]
            if delta >= 0:
                current[marker] = delta
        if event.startswith("guest fault component=Dock "):
            current["dock_faults"] = current.get("dock_faults", 0) + 1
        if event.startswith("guest fault component=MenuBarAgent "):
            current["menu_faults"] = current.get("menu_faults", 0) + 1
        mappings = re.fullmatch(r"guest mappings freed=(\d{1,5}) live=(-?\d{1,5}) complete=([01])", event)
        if mappings:
            current["mappings_last_live"] = int(mappings[2])
            if mappings[3] == "0" or int(mappings[2]) < 0:
                current["mapping_warnings"] = current.get("mapping_warnings", 0) + 1
        if event.startswith("guest fault "):
            current["faults"] += 1
        if event.startswith("guest lost "):
            current["guest_lost_records"] = current.get("guest_lost_records", 0) + 1
        if event.startswith("OHOS panel readback retry_in_ms="):
            current["readbacks"] += 1
        # Each Rust diagnostic source is capped. A remap is a successful placement.
        texture = re.fullmatch(r"gpu texture event=(remap|surface_busy|surface_refused|unsupported_state|"
                               r"unbound|view_mismatch)", event)
        if texture:
            samples = current.setdefault("texture_event_samples", {})
            samples[texture[1]] = samples.get(texture[1], 0) + 1
        create = re.fullmatch(r"INFO reims_vgpu::pipeline: create graphics=([01]) words=([0-9]{1,12}) "
                              r"fragment=([0-9]{1,12}) elapsed_us=([0-9]{1,16}) ok=([01])", event)
        if create:
            us = int(create[4])
            current["slow_creates"] += us >= 50000
            current["failed_creates"] += create[5] == "0"
            current["longest_create_us"] = max(us, current["longest_create_us"] or 0)
            if ("desktop_stage_ms" not in current and int(create[3]) <= int(create[2]) and
                    us > current.get("longest_pre_desktop_create", {}).get("elapsed_us", 0)):
                current["longest_pre_desktop_create"] = dict(
                    time_ms=int(at), graphics=create[1] == "1", words=int(create[2]),
                    fragment_words=int(create[3]), elapsed_us=us, ok=create[5] == "1")
        cache = re.fullmatch(r"INFO reims_vgpu::pipeline: cache bytes=(\d{1,10}) previous=(\d{1,10}) extra=([01])", event)
        if cache:
            # The driver size is sampled before I/O. It does not prove a
            # successful atomic replace or a hit on the next launch.
            current["last_pipeline_cache_check"] = dict(time_ms=int(at), size=int(cache[1]),
                                                        previous=int(cache[2]), extra=cache[3] == "1")
        seed = re.fullmatch(r"gpu large seed bytes=([0-9]{1,7}) accepted=([01])", event)
        if seed and int(seed[1]) <= 4 << 20 and (seed[2] == "0" or int(seed[1]) > 32):
            current["large_pipeline_seed"] = dict(time_ms=int(at), size=int(seed[1]), accepted=seed[2] == "1")
        large = re.fullmatch(r"gpu large saved bytes=([0-9]{1,7})", event)
        if large and 32 < int(large[1]) <= 4 << 20:
            current["large_pipeline_save"] = dict(time_ms=int(at), size=int(large[1]))
        saved = re.fullmatch(r"gpu cache saved bytes=(\d{1,9})", event)
        if saved and 32 <= int(saved[1]) <= (256 << 20):
            current["last_pipeline_cache_save"] = dict(time_ms=int(at), size=int(saved[1]))
        writer = re.match(r"OHOS panel writer (pending|done) (?:surface=\d+ )?q=(\d+) wanted=(\d+) ", event)
        if writer:
            key = writer[2], writer[3]
            if writer[1] == "pending":
                pending.setdefault(key, mono)
            elif key in pending:
                delta = mono - pending.pop(key)
                if delta >= 0:
                    current["writer_wait_ms"] = max(delta, current["writer_wait_ms"] or 0)
    # In an on-demand-only domain both Finder and Dock can be running with
    # placeholder icons while SystemUIServer has not started. This is still
    # only a log completeness check. Verify interactions on the real panel.
    for run in runs:
        run.pop("_web_requests").finish(run)
        run.pop("_startup_sample", None)
        run.pop("_web_deferred", None)
        run.pop("_web_loss", None)
        run.pop("_app_order", None)
        run.pop("_safari_mono", None)
        if "desktop_stage_ms" in run:
            dock = min((run[k] for k in ("dock_overlay_ms", "dock_custom_ms") if k in run), default=None)
            markers = (run.get("system_ui_exec_ms"), run.get("finder_exec_ms"), run["backdrop_ms"], dock)
            complete = None not in markers
            run["desktop_components_seen"] = complete
            run["desktop_complete_at_stage"] = complete and max(markers) <= run["desktop_stage_ms"]
            if complete:
                run["desktop_components_ms"] = max(markers)
    return runs


def import_attempts(lines):
    """Time native restore phases independently of the desktop launch clock."""
    phases = ("verify", "system", "data", "cryptex", "apps", "desktop", "cache", "index", "commit")
    event = re.compile(r"([0-9]{1,16}) mono=([0-9]{1,16}) import "
                       r"(?:phase=([a-z]+)|finished ok=([01]) cancelled=([01]))")
    attempts = []
    current = None
    for line in lines:
        if re.fullmatch(r"[0-9]{1,16} (?:host started .*|launch requested|import status 0)", line):
            current = None
            continue
        match = event.fullmatch(line)
        if not match or (match[3] and match[3] not in phases):
            continue
        at, mono = int(match[1]), int(match[2])
        phase = match[3]
        if current and (mono < previous or (phase and phases.index(phase) <= phases.index(last))):
            current = None
        if current is None:
            current = {"first_event_ms": at, "phase_offsets_ms": {}}
            attempts.append(current)
            start = mono
        if phase:
            current["phase_offsets_ms"][phase] = mono - start
            previous, last = mono, phase
        else:
            current.update(ok=match[4] == "1", cancel_requested=match[5] == "1")
            if "verify" in current["phase_offsets_ms"]:
                current["verify_to_finish_ms"] = mono - start
            current = None
    return attempts[-16:]


def inspect(path):
    if path.stat().st_size > 3 * LIMIT:
        raise ValueError("oversized archive")
    with ZipFile(path) as archive:
        entries = archive.infolist()
        names = set(archive.namelist())
        if (len(entries) != len(names) or names not in ({"manifest.json", ACTIVE}, {"manifest.json", *BOTH})
                or any(i.file_size > LIMIT for i in entries)):
            raise ValueError("unexpected diagnostic ZIP contents")
        status = json.loads(archive.read("manifest.json"))
        logs = BOTH if BOTH[0] in names else [ACTIVE]
        if status.get("schema") != 1 or status.get("logs") != logs:
            raise ValueError("unexpected manifest")
        lines = [line for name in logs for line in archive.read(name).decode("ascii").splitlines()]
        result = {"lost_batches": status.get("lostBatches"), "host_events": host_events(lines),
                  "graphics_checks": graphics_checks(lines), "launches": summarize(lines)}
        if attempts := import_attempts(lines):
            result["imports"] = attempts
        if native := native_crashes(lines):
            result["native_crashes"] = native
        if tail := rotated_session(lines):
            result["rotated_session"] = tail
        return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    print(json.dumps(inspect(parser.parse_args().archive), indent=2))
