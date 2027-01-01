#!/usr/bin/env python3
"""Zijin bring-up diagnostics. No root switch, log clearing or automatic uploads."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile

SERVICES = ("vendor.fps_hal", "vendor.camera-provider-2-4", "vendor.qrtr-ns",
            "vendor.msm_irqbalance", "time_daemon", "vendor.per_mgr",
            "vendor.per_proxy", "vendor.dataqti", "vendor.atfwd", "adbd")
PIDS = "getprop | grep -F '[init.svc_debug_pid.'"
PROBES = {
    "wlfw": "cat /sys/kernel/debug/zijin_qrtr/wlfw_count",
    "pids_begin": PIDS,
    "ram_stats": "cat /sys/module/ramoops/parameters/zijin_stats",
    "ram_console": "if test -f /sys/fs/pstore/console-ramoops-0; then cat /sys/fs/pstore/console-ramoops-0; fi",
    "consoles": "cat /proc/consoles",
    "service_states": "getprop | grep -F '[init.svc.'",
    "interfaces": "for p in /dev/rtc0 /dev/ttyHS0 /dev/btpower /dev/media0 /sys/devices/system/cpu/cpu0/rq-stats/def_timer_ms; do if test -e \"$p\"; then echo \"$p=1\"; else echo \"$p=0\"; fi; done",
    "usb": "cat /sys/kernel/debug/zijin_usb",
    "flow": "cat /sys/kernel/debug/zijin_usb_flow",
    "trace": "cat /sys/kernel/debug/zijin_usb_trace",
    "gaps": "cat /sys/kernel/debug/zijin_usb_gaps",
    "display": "cat /sys/kernel/debug/zijin_display",
    "frames": "cat /sys/kernel/debug/zijin_frames",
    "tx_faults": "cat /sys/kernel/debug/zijin_tx_faults",
    "touch": "cat /sys/bus/platform/drivers/geni_spi/se13_result",
    "input": "cat /proc/bus/input/devices",
    "peers": "cat /sys/bus/platform/devices/*smp2p*/peer_items",
    "battery": "cat /sys/class/power_supply/qcom-battmgr-bat/capacity",
    "audio": "cat /proc/asound/cards",
    "bluetooth": "getprop init.svc.vendor.bluetooth-1-0-qti",
    "vibrator": "getprop init.svc.vendor.qti.vibrator",
    "regulators": "cat /sys/kernel/debug/regulator/regulator_summary",
    "clocks": "cat /sys/kernel/debug/clk/clk_summary",
    "drm": "cat /sys/kernel/debug/dri/0/state",
    "runtime_pm": "cat /sys/bus/platform/devices/a600000.dwc3/power/runtime_status",
    "pressure": "cat /proc/pressure/cpu /proc/pressure/io /proc/pressure/memory",
    "speed": "cat /sys/class/udc/*/current_speed",
    "probes": "cat /sys/kernel/debug/zijin_probe_times",
    "dynamic": "p=/sys/kernel/debug/dynamic_debug/control; test -r $p || p=/proc/dynamic_debug/control; grep -cE 'drivers/usb/(dwc3/|gadget/function/f_fs[.]c)' $p; test $? -le 1",
    "tracepoints": "grep -E '^(dwc3|ath11k|gadget|usb_gadget|cfg80211|rpm):' /sys/kernel/tracing/available_events",
    "reboot": "cat /sys/kernel/debug/zijin_reboot",
    "remoteproc": "ls -1 /sys/class/remoteproc",
    "wpss_runtime": """for p in /sys/class/remoteproc/remoteproc*; do
        test -r "$p/name" || continue
        test "$(cat "$p/name")" = 'soc:qcom,wpss@8a00000' || continue
        echo "state=$(cat "$p/state")"
        test "$(cat "$p/firmware")" = wpss.mdt && echo stock_mdt=1
        done
        if test -e /sys/kernel/icnss/wpss_boot; then echo legacy=1; else echo legacy=0; fi""",
    "pstore_kernel": "for p in /sys/fs/pstore/dmesg-* /sys/fs/pstore/console-*; do if test -f \"$p\"; then cat \"$p\" || exit 1; fi; done",
    "wifi": "ls /sys/class/net",
    "wifi_layout": "cat /sys/kernel/debug/zijin_wlan",
    "wifi_dt": "cd /sys/bus/platform/devices/17a10040.qcom,wcn6750/of_node || exit 3; for p in compatible reg qcom,rproc memory-region qcom,wlan-msa-fixed-region; do if test -r \"$p\"; then echo \"$p=$(od -An -v -tx1 \"$p\" | tr -d ' \\n')\"; fi; done",
    "rpmsg": "ls -1 /sys/bus/rpmsg/devices",
    "ram_ecc": "cat /sys/module/ramoops/parameters/ecc",
    "ramoops": "cd /sys/module/ramoops/parameters || exit 3; for p in mem_size record_size console_size pmsg_size ftrace_size; do echo \"$p=$(cat $p)\"; done",
    "wifi_driver": "readlink /sys/bus/platform/devices/17a10040.qcom,wcn6750/driver",
    "wpss": "readlink /sys/bus/platform/devices/soc:qcom,wpss@8a00000/driver",
    "adsp": "readlink /sys/bus/platform/devices/3700000.qcom,lpass/driver",
    "fingerprint": "readlink /sys/bus/platform/devices/soc:fingerprint_goodix/driver",
    "fp_transport": "cat /sys/bus/platform/devices/soc:fingerprint_goodix/transport",
    "hal": "getprop init.svc.vendor.fps_hal; getprop init.svc.vendor.camera-provider-2-4",
    "power": "dumpsys power | grep -E 'mWakefulness=|mLast(Sleep|Wake)'",
    "irq": "cat /proc/interrupts",
    "deferred": "cat /sys/kernel/debug/devices_deferred",
    "pstore_index": "ls -1 /sys/fs/pstore",
    "config": "zcat /proc/config.gz",
    "boot_log": "cat /sys/kernel/debug/zijin_klog",
    "kernel": "dmesg",
    "buffers": "logcat -g",
    "crashes": "logcat -b crash -d -v monotonic",
    "android": "logcat -b system -b main -b events -d -v monotonic",
    "pids_end": PIDS + " | sort",
    "usb_end": "cat /sys/kernel/debug/zijin_usb",
    "ram_end": "cat /sys/module/ramoops/parameters/zijin_stats",
}
DRIVERS=("wifi_driver","wpss","adsp","fingerprint")
for key in DRIVERS:
    path=PROBES[key].split()[1]
    PROBES[key]=f'test -d {path[:-7]} || exit 3; if test -L {path}; then readlink {path}; else echo unbound; fi'
IDENTITY = "getprop ro.product.device; uname -r; cat /proc/sys/kernel/random/boot_id; id -u; cat /proc/uptime"

def ram_stats(text):
    m=re.fullmatch(r"token=([0-9a-f]{16}) bytes=([0-9]{1,19})",text.strip())
    if m and int(m[1],16):
        return m[1],int(m[2])

def previous_console(data, previous):
    """Compare private captures. Return no raw token, path or log line."""
    old=ram_stats(previous)
    new=ram_stats(data.get("ram_stats",""))
    if not old or not new or old[0]==new[0] or not old[1]:
        return "invalid_pair"
    text=data.get("ram_console","")
    if not text.strip():
        return "missing"
    marks=re.findall(r"\bzj-pstore: (begin|end) token=([0-9a-f]{16}) (slots=6 console=524288|action=\d+)[ \t\r]*$",text,re.M)
    if not marks:
        return "unmarked"
    if {v for _,v,_ in marks}!={old[0]} or any((k=="end")!=s.startswith("action=") for k,_,s in marks):
        return "mismatch"
    return "matched_end" if any(k=="end" for k,_,_ in marks) else "matched_begin"

def console_overlap(kernel,console):
    """Only compare unique, exact timestamps and equal-length payloads."""
    def unique(pattern,raw):
        rows={}
        for stamp,line in re.findall(pattern,raw.replace(b"\r\n",b"\n"),re.M):
            rows[stamp]=line if stamp not in rows else None
        return rows
    ref=unique(rb"^\[ *(\d+\.\d{6})\] (.+)$",kernel)
    seen=unique(rb"^\[ *(\d+\.\d{6})\]\[ *[TC]\d+\] (.+)$",console)
    lines=size=diff=single=0
    for t,b in seen.items():
        a=ref.get(t)
        if not a or not b or len(a)!=len(b):
            continue
        lines+=1
        size+=len(a)
        for x,y in zip(a,b):
            if x!=y:
                diff+=1
                single+=int(((x^y)&((x^y)-1))==0)
    return dict(lines=lines,compared_bytes=size,different_bytes=diff,single_bit_bytes=single)

def summary(data):
    # Never echo arbitrary device strings, paths, log lines or identifiers.
    data={k:v.replace("\r\n","\n") for k,v in data.items()}
    report = {}
    if "consoles" in data:
        report["ram_console_registered"]=bool(re.search(r"^ramoops-?\d+\s+[-R]W[-U] \(E",data["consoles"],re.M))
    a,b=(ram_stats(data.get(k,"")) for k in ("ram_stats","ram_end"))
    if a and b and a[0]==b[0] and b[1]>=a[1]:
        report["ram_bytes_written"]=b[1]
        report["ram_bytes_delta"]=b[1]-a[1]
    if data.get("ram_ecc","").strip()=="64":
        report["ecc64"]=True
    if data.get("ram_ecc","").strip()=="32":
        report["ecc32"]=True
    if "tx_faults" in data:
        report["scanout_faults"]={k:int(v) for k,v in re.findall(
            r"\b(sid900|sidd00|sid902|first_ns|last_ns|pre_cmd|pre_flush|post_pp)=(\d+)\b",data["tx_faults"])}
        f=report["scanout_faults"]
        if {"sid900","sidd00","first_ns","last_ns","pre_cmd","pre_flush","post_pp"}<=f.keys():
            n=f["sid900"]+f["sidd00"]
            if 0<f["first_ns"]<=f["last_ns"] and n>0:
                report["scanout_span_us"]=(f["last_ns"]-f["first_ns"])//1000
                report["scanout_all_before_cmd_and_flush"]=f["pre_cmd"]==f["pre_flush"]==n and not f["post_pp"]
    if "kernel" in data:
        report["qrtr_late_hello_rc"]=[int(x) for x in re.findall(r"zj-qrtr: late hello rc=(-?\d{1,6})\b",data["kernel"])][-8:]
        report["qrtr_remote_services"]=[dict(service=int(s),instance=int(i),node=int(n)) for s,i,n in re.findall(r"zj-qrtr: remote service=(\d{1,10}) instance=(\d{1,10}) node=(\d{1,10})\b",data["kernel"])][-32:]
        steps=re.findall(r"zj-wpss: stage=(enter|prepare|rails|xo|metadata|segments|auth|ready|handover|timeout_shutdown|stop) rc=(-?\d{1,10})\b",data["kernel"])
        report["wpss_stages"]=[dict(stage=k,rc=int(v)) for k,v in steps[-24:]]
        report["wpss_start_requests_seen"]=sum(k=="enter" for k,v in steps)
        report["kernel_alerts"]={k:len(re.findall(p,data["kernel"],re.M)) for k,p in {
            "oops":r"\bOops:", "bug":r"\bBUG:", "warning":r"\bWARNING: CPU:",
            "lockup":r"\b(?:soft|hard) lockup\b","panic":r"\bKernel panic -",
            "hung":r"blocked for more than \d+ seconds"}.items()}
    if "ram_console" in data:
        report["ram_console_nuls"]=data["ram_console"].count("\0")
        report["ram_console_foreign_words"]=(
            "\x02CZZ\0\0\0\0\0GZZ" in data["ram_console"])
        footer=re.search(r"\nECC: (?:No errors detected|(\d+) Corrected bytes, (\d+) unrecoverable blocks)\s*\Z",data["ram_console"])
        if footer:
            report["ecc_previous"]=dict(corrected=int(footer[1] or 0),bad=int(footer[2] or 0))
        report["ram_previous_nonempty"]=bool(data["ram_console"].strip())
    if "wlfw" in data and re.fullmatch(r"[0-9]{1,9}",data["wlfw"].strip()):
        report["wlfw_count"]=int(data["wlfw"].strip())
    if "wpss_runtime" in data:
        runtime=data["wpss_runtime"].splitlines()
        states=[x[6:] for x in runtime if x.startswith("state=")]
        report["wpss_runtime"]={
            "state": states[0] if len(states)==1 and states[0] in
                ("offline","suspended","running","crashed","deleted","attached","detached") else None,
            "stock_mdt":"stock_mdt=1" in runtime,
            "legacy_boot_node":"legacy=1" in runtime}
    if "service_states" in data:
        states = dict(re.findall(r"^\[init\.svc\.([^]]+)\]: \[(running|stopped|restarting|stopping)\]$",
                                 data["service_states"],re.M))
        report["service_states"]={k:states[k] for k in SERVICES if k in states}
    if "interfaces" in data:
        report["interfaces"]={k:v=="1" for k,v in re.findall(
            r"^/(?:dev/|sys/devices/system/cpu/cpu0/rq-stats/)(rtc0|ttyHS0|btpower|media0|def_timer_ms)=([01])$",data["interfaces"],re.M)}
    if "pids_begin" in data and "pids_end" in data:
        samples=[dict(re.findall(r"^\[init\.svc_debug_pid\.([^]]+)\]: \[([1-9]\d*)\]$",data[k],re.M))
                 for k in ("pids_begin","pids_end")]
        a,b=samples
        report["pid_changed_between_samples"]={s:a[s]!=b[s] if s in a and s in b else None for s in SERVICES}
    if "kernel" in data:
        log=data["kernel"]
        report["retained_init_exits"]={}
        for s in SERVICES:
            exits=re.findall(r"Service '"+re.escape(s)+r"' \(pid \d+\) (exited with status|received signal) \d+",log)
            report["retained_init_exits"][s]={"exit":exits.count("exited with status"),
                                               "signal":exits.count("received signal")}
    if "boot_log" in data or "kernel" in data:
        boot_and_ring=data.get("boot_log","")+"\n"+data.get("kernel","")
        report["arc_ready"]={res:{"floor":int(floor),"count":int(count)}
            for res,floor,count in re.findall(
                r"zj-arc: (cx|mx)\.lvl ready floor=(\d{1,2}) count=(\d{1,2})\b",boot_and_ring)}
        report["arc_vote_seen"]=sorted(set(re.findall(
            r"zj-arc: (cx|mx)\.lvl active=\d{1,2} sleep=\d{1,2}\b",boot_and_ring)))
        report["arc_vote_errors"]=sorted(set(re.findall(
            r"zj-arc: (cx|mx)\.lvl vote failed rc=(-\d{1,4})\b",boot_and_ring)))
        report["panel_fault_markers"]={
            "tx_retired":"zj-k9e TX page retired until reboot" in boot_and_ring,
            "dcs_0a_tx_timeout":bool(re.search(
                r"cmd dma tx failed, type=0x6, data0=0xa, len=4, ret=-110\b",boot_and_ring)),
            "backlight_shutdown":bool(re.search(
                r"panel-xiaomi-k9e [^\n]*failed to enable backlight: -108\b",boot_and_ring)),
        }
        panel=re.search(r"zj-k9e: power_mode rc=(-?\d{1,4})(?: value=(\d{1,3}))?",boot_and_ring)
        if panel:
            report["panel_mode_rc"]=int(panel[1])
            if not int(panel[1]) and panel[2] and int(panel[2]) <= 255:
                report["panel_mode_raw"]=int(panel[2])
        report["wpss_missing_proxy_domains"]="zj-wpss: missing CX/MX proxy domains" in boot_and_ring
        report["wpss_supply_failures"]=sorted(set(re.findall(
            r"zj-wpss: (vdd_cx|vdd_mx) (unavailable|lacks ARC levels)\b",boot_and_ring)))
        rtc=re.search(r"zj-rtc: mappings=(\d{1,3}) local=(\d{1,3})",boot_and_ring)
        if rtc:
            report["rtc_mappings"]={"total":int(rtc[1]),"local":int(rtc[2])}
        report["qrtr_bind_errors"]=sorted(set(map(int,re.findall(
            r"zijin: control (?:bind permission|port occupied|bind failed|bind node mismatch) rc=(-\d{1,4})\b",boot_and_ring))))
        report["rtc_registration_rc"]=sorted(set(map(int,re.findall(
            r"zj-rtc: observer registration rc=(-?\d{1,4})\b",boot_and_ring))))[:4]
        for key,stage in (("rtc_map_rc","observer map"),("rtc_read_rc","initial read")):
            report[key]=sorted(set(map(int,re.findall(
                r"zj-rtc: "+stage+r" rc=(-?\d{1,4})\b",boot_and_ring))))[:4]
        owner=re.search(r"zijin: control bind permission rc=-13 occupied=([01]) kernel_owner=([01])\b",boot_and_ring)
        if owner:
            report["qrtr_control"]={"occupied":owner[1]=="1","kernel_owner":owner[2]=="1"}
    if "wifi_dt" in data:
        dt=dict(re.findall(r"^([\w,-]+)=([a-f0-9]+)$",data["wifi_dt"],re.M))
        report["wifi_resources"]={
            "stock_binding":dt.get("compatible")==b"qcom,wcn6750\0".hex(),
            "first_reg_size_zero":dt["reg"][8:16]=="00000000" if len(dt.get("reg",""))>=16 else None,
            "rproc_phandle":"qcom,rproc" in dt,
            "memory_region":"memory-region" in dt,
            "fixed_msa":"qcom,wlan-msa-fixed-region" in dt}
    if "peers" in data:
        report["smp2p"]={pid:{k:int(v) for k,v in re.findall(r"\b(stock_edge|item443|item617|item478|item479|item480)=(-?\d+)",line)}
                         for pid,line in re.findall(r"^pid=(2|13) (.*)$",data["peers"],re.M)}
    if "ramoops" in data:
        report["ramoops"]={k:int(v,0) for k,v in re.findall(r"^(mem_size|record_size|console_size|pmsg_size|ftrace_size)=(0x[a-f0-9]+|[0-9]+)$",data["ramoops"],re.M)}
        if "console_size" in report["ramoops"]:
            report["ramoops_console_allocated"]=report["ramoops"]["console_size"]>0
    for key in ("android","crashes"):
        if key in data:
            stamps=re.findall(r"^\s*(\d{1,10})\.(\d{3})\d*\s",data[key],re.M)
            if stamps:
                report[key+"_retained_ms"]=[int(s)*1000+int(ms) for s,ms in (stamps[0],stamps[-1])]
    stage=re.search(r"\bstage=(stock_gpi_domains|engine_init|engine_irq|register|ready|route|irq|legacy_fifo_resources)\b",data.get("touch",""))
    if stage:
        report["touch_stage"]=stage[1]
    if "gaps" in data:
        fields="start end ticks pending_in irq setup reset irq_delta setup_delta reset_delta next rc".split()
        report["usb_gaps"]=[dict(zip(fields,map(int,row))) for row in re.findall(
            r"^start=(\d+) end=(\d+) ticks=(\d+) pending_in=(\d+) irq=(\d+) setup=(\d+) reset=(\d+) deltas=(\d+),(\d+),(\d+) next=(-?\d+) rc=(-?\d+)$",
            data["gaps"],re.M)][:16]
        gap_header=re.search(r"\bhz=(\d+) origin=(\d+)",data["gaps"])
        if gap_header and int(gap_header[1]):
            for gap in report["usb_gaps"]:
                if (gap["end"]-gap["start"])%2**32==gap["ticks"]:
                    gap["start_ms"]=((gap["start"]-int(gap_header[2]))%2**32)*1000//int(gap_header[1])
                    gap["duration_ms"]=gap["ticks"]*1000//int(gap_header[1])
    err=re.search(r"^ctl_last_error rc=(-?\d+) tick=(\d+) seq=(\d+)",data.get("display",""),re.M)
    if err:
        report["last_ctl_error"]=dict(zip(("rc","tick","seq"),map(int,err.groups())))
    for key in ("bluetooth","vibrator"):
        report[key+"_service_running"]=data[key].strip()=="running" if key in data else None
    for key in ("battery","dynamic"):
        if re.fullmatch(r"\d{1,7}",data.get(key,"").strip()):
            report[key]=int(data[key])
    report["debug_flags"]={k:("CONFIG_"+k+"=y") in data["config"].splitlines() for k in
        "DEBUG_INFO_DWARF5 DYNAMIC_DEBUG_CORE ATH11K_AHB ATH11K_DEBUGFS ATH11K_TRACING QCOM_Q6V5_PAS PSTORE_RAM".split()} if "config" in data else None
    report["tracepoint_counts"]={k:len(re.findall("^"+k+":",data["tracepoints"],re.M))
        for k in ("dwc3","ath11k","gadget","usb_gadget","cfg80211","rpm")} if "tracepoints" in data else None
    for key in DRIVERS:
        if key in data:
            report[key+"_bound"]=data[key].strip()!="unbound"
    for key in ("boot_log","trace"):
        if key in data:
            report[key+"_header"]={k:int(v) for k,v in re.findall(
                r"\b(dropped|total|head|tail|end|hz|init_limited)=(\d{1,12})",data[key].splitlines()[0])}
    if "trace" in data:
        allowed={"udc_none","udc_bind","power_key","charger_pd","haptic_id","touch_probe","panel_on_start","panel_on_end",
                 "panel_off_start","panel_off_end","reset","connect_done","address","enable",
                 "disable","suspend","resume","config","done_out","done_in","stall","g1_store",
                 "g1_remove","ep_dequeue_started","queue_in","queue_out",
                 "init_action_ffs_adb","init_g1_cmd_failed","disconnect"}
        report["events"]=[dict(seq=int(n),tick=int(t),event=k,result=int(rc))
            for n,t,k,rc in re.findall(r"^(\d+) (\d+) (\w+) (-?\d+) ",data["trace"],re.M)
            if k in allowed][-224:]
        hz=report["trace_header"].get("hz")
        origin=re.search(r"\borigin=(\d{1,10})",data["trace"].splitlines()[0])
        if hz and origin:
            for event in report["events"]:
                event["boot_ms"]=((event["tick"]-int(origin[1]))%2**32)*1000//hz
                if event["event"] in ("udc_none","udc_bind"):
                    event["init_writer"]=event.pop("result")==1
            # Do not pair across a skipped sequence number or a ring overwrite.
            events=report["events"]
            report["usb_suspend_reset_ms"]=[
                [a["boot_ms"],b["boot_ms"]] for a,b in zip(events,events[1:])
                if a["event"]=="suspend" and b["event"]=="reset" and b["seq"]==a["seq"]+1
                and 0<=b["boot_ms"]-a["boot_ms"]<=1000]
        report["trace_rows_overwritten"]=max(0,report["trace_header"].get("total",0)-
            len(re.findall(r"^\d+ \d+ \w+ -?\d+ ",data["trace"],re.M)))
    if "boot_log" in data:
        scratch=re.findall(r"zj-wlan: scratch alloc=([01]) inside=([01]) mapped=([01]) boot=0\b",data["boot_log"])
        if scratch:
            report["wlan_scratch"]=dict(zip(("allocated","inside","mapped"),map(int,scratch[-1])))
        report["wlan_stock_pool_selected"]="zj-wlan: stock IOVA pool selected" in data["boot_log"]
        faults=re.findall(r"Unhandled context fault: [^\n]*?cbfrsynra=(0x[0-9a-f]+), cb=(\d+)",data["boot_log"])
        report["smmu_faults_retained"]=len(faults)
        # Context bank numbers can change across boots. These are only
        # rate-limited messages, not IRQ handler counters.
        display_banks=[int(cb) for sid,cb in faults if sid in ("0x900","0xd00")]
        report["smmu_display_messages"]=len(display_banks)
        report["smmu_display_banks"]=sorted(set(display_banks))
        report["smmu_cb10_display_candidates"]=sum(cb=="10" and sid in ("0x900","0xd00") for sid,cb in faults)
        report["regulatory_db_missing"]="Direct firmware load for regulatory.db failed with error -2" in data["boot_log"]
        aperture=re.findall(r"zj-wlan: aperture=(0x[0-9a-f]+)\.\.(0x[0-9a-f]+) forced=([01]) bus_limit=(0x[0-9a-f]+)",data["boot_log"])
        if aperture:
            lo,hi,forced,limit=map(lambda x:int(x,0),aperture[-1])
            report["wlan_aperture"]=dict(forced=bool(forced),bus_limit_set=bool(limit),
                matches_stock_pool=(lo,hi)==(0xa0000000,0xafffffff),ends_at_36bit_max=hi==(1<<36)-1)
        preflight=re.findall(r"zj-wlan: preflight dma_domain=([01]) msi=([01]) rails=(-?\d+),(-?\d+),(-?\d+) boot=0\b",data["boot_log"])
        if preflight:
            report["wlan_preflight_last"]=dict(zip(
                ("dma_domain","msi","rfa_rc","xo_rc","cx_mx_rc"),map(int,preflight[-1])))
        route=re.findall(r"zj-se13: guarded route rc=(-?\d+)\b",data["boot_log"])
        if route:
            report["se13_route_rc"]=int(route[-1])
        report["touch_engine"]={k:int(v) for k,v in re.findall(
            r"\b(split_dma_rc|ring_ready|payload_ready|fifo_off)=(-?\d+)",data["boot_log"])}
    if "kernel" in data:
        report["retained_ctl_disabled_messages"]=len(re.findall(
            r"encoder is disabled id=\d+, callback=dpu_encoder_phys_cmd_ctl_start_irq",data["kernel"]))
    if "flow" in data:
        rows=[tuple(map(int,m)) for m in re.findall(
            r"^(\d+) (\d+) step=\d+ rc=-?\d+ irq=\d+ setup=\d+ reset=\d+ q=(\d+),\d+ done=(\d+),",data["flow"],re.M)]
        hz=re.search(r"\bhz=(\d+)",data["flow"])
        if hz and int(hz[1]):
            report["pending_in_intervals_ms"]=[
                ((b[0]-a[1])%2**32)*1000//int(hz[1]) for a,b in zip(rows,rows[1:])
                if a[2]>a[3] and ((b[0]-a[1])%2**32)>=2*int(hz[1])]
    for key, pattern in {
        "usb": r"\b(reset|disconnect|stall|suspended_irq)=(\d+)",
        "display": r"\b(ctl_ok|ctl_err|tx_err|timeout|wouldblock_empty|other_remaining)=(\d+)",
        "wifi_layout": r"\b(layout_rc|wpss_ref|msa_kib|pas_built|cx_corner|mx_corner|genpd_dt|signals_rc|smp2p_bound|qmp_bound|rsc_bound)=(-?\d+)",
        "touch": r"\b(attempts|rc)=(-?\d+)",
        "fp_transport": r"\b(opens|resets|subscriptions|irqs|delivered|open|enabled)=(\d+)",
        "gaps": r"\b(rows|hz)=(\d+)",
    }.items():
        if key in data:
            report[key] = {k:int(v) for k,v in re.findall(pattern,data[key])}
    for key in ("usb","usb_end"):
        if key in data:
            for direction,count,errors in re.findall(r"adb_done_(in|out) count=(\d+) errors=(\d+)",data[key]):
                report[key+"_"+direction] = {"completed":int(count),"errors":int(errors)}
    if "wifi" in data:
        report["wlan0_present"] = "wlan0" in data["wifi"].split()
    if "audio" in data:
        report["no_soundcards_marker"] = "no soundcards" in data["audio"]
    if "crashes" in data:
        report["bluetooth_hci_init_abort_count"]=data["crashes"].count(
            "initializationComplete: status == HidlStatus::SUCCESS")
        report["retained_crash_markers"] = {
            k:data["crashes"].count(v) for k,v in
            (("camera","CSLQueryCameraPlatform+"),("fingerprint","BiometricsFingerprint::setActiveGroup"),
             ("bluetooth","Cmdline: com.android.bluetooth\n"),
             ("segv","Fatal signal 11"),("java","FATAL EXCEPTION"))}
        for tag,pattern in (("camera",r"CSLQueryCameraPlatform\+(\d{1,8})"),
                            ("fingerprint",r"BiometricsFingerprint::setActiveGroup[^+]*\+(\d{1,8})")):
            report[tag+"_frame_offsets"]=sorted(set(map(int,re.findall(pattern,data["crashes"]))))[:8]
    return report

def run(argv,timeout=10):
    try:
        res=subprocess.run(argv,stdin=subprocess.DEVNULL,capture_output=True,timeout=timeout)
        return res.returncode,res.stdout,res.stderr
    except subprocess.TimeoutExpired as exc:
        return -1,exc.stdout or b"",exc.stderr or b""

def main():
    ap=argparse.ArgumentParser(description="Read-only zijin snapshot / 只读采集。PRIVATE contains personal logs; review only share.zip for sharing. 不要发布 PRIVATE。Exit 0: core probes passed, not all hardware working. Exit 2: incomplete.")
    ap.add_argument("--adb",default=os.environ.get("ADB","adb"))
    ap.add_argument("-s","--serial")
    ap.add_argument("--out",type=Path,default=Path.home())
    ap.add_argument("--previous",type=Path,help="Previous local snapshot directory / 上次采集目录，核对跨启动控制台")
    args=ap.parse_args()
    previous=None
    if args.previous:
        loc=args.previous/"PRIVATE"/"ram_stats.txt"
        if not loc.is_file() or loc.stat().st_size>128:
            ap.error("Missing or invalid previous PRIVATE/ram_stats.txt")
        previous=loc.read_text(encoding="ascii")
        if not ram_stats(previous):
            ap.error("Previous snapshot has no valid ramoops marker")
    adb=shutil.which(args.adb)
    if not adb: ap.error("Set --adb to the platform-tools adb executable")
    cli=[adb]+(["-s",args.serial] if args.serial else [])
    def shell(cmd,timeout=10):
        return run(cli+["shell","-T",cmd],timeout)
    def identity():
        rc,out,_=shell(IDENTITY,6)
        lines=out.decode(errors="replace").splitlines()
        if rc or len(lines)!=5 or lines[0]!="zijin" or not re.fullmatch(r"[0-9a-f-]{36}",lines[2]):
            return None
        return lines
    before=identity()
    if not before: ap.error("Expected a reachable zijin. Specify -s if multiple devices are attached.")
    ver=re.search(r"-v(\d{3,4})-",before[1])
    version=int(ver[1]) if ver else None
    os.umask(0o077)
    dest=Path(tempfile.mkdtemp(prefix="zijin-debug-",dir=args.out))
    private=dest/"PRIVATE"
    private.mkdir()
    print(dest,flush=True)
    (private/"identity.json").write_text(json.dumps(before))
    statuses=dict.fromkeys(PROBES,"not_run")
    data={}
    started=time.monotonic()
    for key,cmd in PROBES.items():
        if version is not None and version < {"wlfw":482,"wifi_layout":470,"gaps":469,"fp_transport":471,"wpss_runtime":475,
                                              "ram_stats":477,"ram_end":477,"ram_console":477,"consoles":477,"ram_ecc":478}.get(key,0):
            statuses[key]="not_applicable"
            continue
        rc,out,err=shell(cmd,20 if key in ("kernel","boot_log","android") else 8)
        (private/(key+".txt")).write_bytes(out)
        (private/(key+".err")).write_bytes(err)
        status="timeout" if rc==-1 else "failed" if rc else "empty" if not out.strip() else "ok"
        statuses[key]=status
        if status=="ok": data[key]=out.decode(errors="replace")
        with (private/"manifest.jsonl").open("a") as log:
            print(json.dumps(dict(probe=key,rc=rc,seconds=round(time.monotonic()-started,3),
                                  size=len(out),sha256=hashlib.sha256(out).hexdigest())),file=log)
        if rc and (not (current:=identity()) or current[:4]!=before[:4]):
            interrupted=True
            break
    else:
        interrupted=False
    after=identity()
    same=bool(not interrupted and after and after[:4]==before[:4])
    metrics=summary(data) if same else {}
    core="usb usb_end trace flow kernel boot_log android display config buffers".split()
    if version is not None and version>=469:
        core+=["gaps","dynamic","tracepoints"]
    if version is not None and version>=470:
        core+=["wifi_layout"]
    ok=bool(same and all(statuses[k]=="ok" for k in core) and
            all(metrics.get(k) for k in ("usb_in","usb_out","usb_end_in","usb_end_out","display","trace_header","boot_log_header"))
            and re.search(r"^\s*(?:<\d+>)?\[\s*\d+\.",data["kernel"],re.M)
            and re.search(r"^\s*\d+\.\d+\s+",data["android"],re.M))
    if version is not None and version>=469:
        ok=bool(ok and metrics.get("dynamic",0)>0 and metrics["gaps"].get("rows")==len(metrics["usb_gaps"])
                and metrics["tracepoint_counts"]["ath11k"] and metrics["debug_flags"]["DEBUG_INFO_DWARF5"])
    if version is not None and version>=470:
        ok=bool(ok and {"layout_rc","wpss_ref","msa_kib","pas_built","cx_corner",
                        "mx_corner","genpd_dt"} <= metrics["wifi_layout"].keys())
    if version is not None and version>=471 and metrics.get("fingerprint_bound"):
        ok=bool(ok and {"opens","resets","subscriptions","irqs","delivered","open",
                        "enabled"} <= metrics.get("fp_transport",{}).keys())
    if version is not None and version>=473:
        ok=bool(ok and {"signals_rc","smp2p_bound","qmp_bound","rsc_bound"} <= metrics["wifi_layout"].keys()
                and metrics.get("rtc_registration_rc"))
    if version is not None and version>=477:
        ok=bool(ok and metrics.get("ram_console_registered") and metrics.get("ram_bytes_written",0)>0
                and metrics.get("ramoops_console_allocated") and statuses["ram_console"] in ("ok","empty"))
    if version==482:
        ok=bool(ok and "wlfw_count" in metrics)
    if version in (477,478,479,480,481,482):
        ok=bool(ok and metrics.get("ramoops")==dict(mem_size=2097152,record_size=262144,
                                                   console_size=524288,pmsg_size=0,ftrace_size=0))
    if version==478:
        ok=bool(ok and metrics.get("ecc32") and "post_pp" in metrics.get("scanout_faults",{}))
    if version in (479,480,481,482):
        usable=349428 if version==479 else 346740
        ok=bool(ok and metrics.get("ecc64") and "post_pp" in metrics.get("scanout_faults",{})
                and f"zj-pstore: ecc=64 usable={usable} " in data.get("boot_log",""))
        if version in (480,481,482):
            ok=bool(ok and "zj-pstore: console_skip=4096 mapped=520192" in data.get("boot_log",""))
    if previous is not None:
        result=previous_console(data,previous) if same else "interrupted"
        metrics["ram_pair"]=result
        ok=bool(ok and result in ("matched_begin","matched_end"))
        ref=args.previous/"PRIVATE"/"kernel.txt"
        if same and statuses["ram_console"]=="ok" and ref.is_file() and ref.stat().st_size<=32*1024*1024:
            sample=console_overlap(ref.read_bytes(),(private/"ram_console.txt").read_bytes())
            metrics["ram_overlap"]=sample
            if sample["different_bytes"]:
                ok=False
        if version in (478,479,480,481,482):
            ok=bool(ok and result=="matched_end" and metrics.get("ecc_previous",{}).get("bad")==0
                    and metrics.get("ram_console_nuls")==0 and not metrics.get("ram_console_foreign_words")
                    and metrics.get("ram_overlap",{}).get("compared_bytes",0)>=4096)
    report=dict(schema=4,version=version,root_shell=before[3]=="0",core_ok=ok,
                same_boot=same,probes=statuses,metrics=metrics)
    payload=json.dumps(report,indent=2,sort_keys=True).encode()
    (dest/"report.json").write_bytes(payload)
    with zipfile.ZipFile(dest/"share.zip","x",zipfile.ZIP_DEFLATED) as z:
        z.writestr("report.json",payload)
    print("Review share.zip only. Never post PRIVATE/.")
    print("Incomplete or empty:",{k:v for k,v in statuses.items() if v!="ok"})
    print("Core checks:",ok)
    return 0 if ok else 2

if __name__=="__main__":
    sys.exit(main())
