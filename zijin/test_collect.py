"""Offline regression tests. No adb required."""
import contextlib
import io
import json
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch
import collect as c


class Snapshot(unittest.TestCase):
    def test_live_wlfw(self):
        for value in ("0","1","2"):
            self.assertEqual(c.summary({"wlfw":value+"\r\n"})["wlfw_count"],int(value))
        for value in ("-1","1 private","0\n1","", "1"*10):
            self.assertNotIn("wlfw_count",c.summary({"wlfw":value}))

    def test_late_hello(self):
        m=c.summary({"kernel":"zj-qrtr: late hello rc=0\nzj-qrtr: remote service=69 instance=769 node=8\nzj-qrtr: remote service=private instance=0 node=1\n"})
        self.assertEqual(m["qrtr_late_hello_rc"],[0])
        self.assertEqual(m["qrtr_remote_services"],[dict(service=69,instance=769,node=8)])
        self.assertNotIn("private",json.dumps(m))

    def test_console_overwrite_outside_overlap(self):
        m=c.summary({"ram_console":"line\n\x02CZZ\0\0\0\0\0GZZ\nECC: No errors detected\n"})
        self.assertTrue(m["ram_console_foreign_words"])
        self.assertEqual(m["ram_console_nuls"],5)
        self.assertEqual(m["ecc_previous"]["bad"],0)
        self.assertFalse(c.summary({"ram_console":"text\n"})["ram_console_foreign_words"])

    def test_wpss_failure(self):
        d=c.summary({"kernel":"ramoops: header\nzj-wpss: stage=enter rc=0\nzj-wpss: stage=ready rc=-110\nzj-wpss: stage=private rc=1\nWARNING: CPU: 2\n","ram_ecc":"64\n"})
        self.assertTrue(d["ecc64"])
        self.assertEqual(d["wpss_stages"][-1],dict(stage="ready",rc=-110))
        self.assertEqual(d["kernel_alerts"]["oops"],0)
        self.assertEqual(d["kernel_alerts"]["warning"],1)
        self.assertNotIn("private",json.dumps(d))

    def test_dynamic_display_bank(self):
        d=c.summary({"boot_log":"Unhandled context fault: fsr=0x402, cbfrsynra=0x900, cb=9\n",
                     "tx_faults":"sid900=270 sidd00=291 sid902=0\nscanout first_ns=1162303176 last_ns=1186185364 pre_cmd=561 pre_flush=561 post_pp=0\n"})
        self.assertEqual(d["smmu_display_banks"],[9])
        self.assertEqual(d["smmu_display_messages"],1)
        self.assertEqual(d["scanout_span_us"],23882)
        self.assertTrue(d["scanout_all_before_cmd_and_flush"])

    def test_v478(self):
        d=c.summary({"ram_console":"private\nECC: 230 Corrected bytes, 2 unrecoverable blocks\n",
                     "ram_ecc":"32\n","tx_faults":"sid900=5 sidd00=7\nscanout pre_flush=10 post_pp=1\n",
                     "boot_log":"zj-wlan: stock IOVA pool selected\nzj-wlan: scratch alloc=1 inside=1 mapped=1 boot=0\n"})
        self.assertEqual(d["ecc_previous"],dict(corrected=230,bad=2))
        self.assertEqual(d["scanout_faults"]["post_pp"],1)
        self.assertTrue(d["ecc32"] and d["wlan_stock_pool_selected"] and d["wlan_scratch"]["mapped"])
        self.assertNotIn("private",json.dumps(d))
        self.assertEqual(c.summary({"ram_console":"\nECC: No errors detected\n"})["ecc_previous"]["bad"],0)
        self.assertNotIn("ecc_previous",c.summary({"ram_console":"\nECC: No errors detected\nextra"}))

    def test_overlap(self):
        k=b"[    1.123456] hello\r\n[    1.123457] secret\n[    1.123457] secret\n"
        p=b"[    1.123456][    T1] iello\n[    1.123457][  T123] secret\n"
        self.assertEqual(c.console_overlap(k,p),dict(lines=1,compared_bytes=5,
                                                     different_bytes=1,single_bit_bytes=1))
        self.assertEqual(c.console_overlap(k,b"")["lines"],0)

    def test_debug_evidence(self):
        d=c.summary({"boot_log":"Unhandled context fault: iova=0xdeadbeef, cbfrsynra=0xd00, cb=10\n"
                     "zj-wlan: aperture=0x0..0xfffffffff forced=1 bus_limit=0x0\n"
                     "Direct firmware load for regulatory.db failed with error -2\n"})
        self.assertEqual(d["smmu_cb10_display_candidates"],1)
        self.assertTrue(d["regulatory_db_missing"])
        self.assertFalse(d["wlan_aperture"]["matches_stock_pool"])
        self.assertTrue(d["wlan_aperture"]["ends_at_36bit_max"])
        self.assertNotIn("deadbeef",json.dumps(d))

    def test_console_identity_and_private_fields(self):
        old="token=0123456789abcdef bytes=4321"
        new="token=aaaaaaaaaaaaaaaa bytes=700"
        d={"ram_stats":new,"ram_end":new.replace("700","830"),
           "consoles":"ramoops-1            -W- (E   p a)\n"}
        self.assertEqual(c.previous_console(d,old),"missing")
        d["ram_console"]="raw private line\n"
        self.assertEqual(c.previous_console(d,old),"unmarked")
        d["ram_console"]+="ramoops: zj-pstore: begin token=0123456789abcdef slots=6 console=524288\n"
        self.assertEqual(c.previous_console(d,old),"matched_begin")
        d["ram_console"]+="ramoops: zj-pstore: end token=0123456789abcdef action=1\n"
        self.assertEqual(c.previous_console(d,old),"matched_end")
        bad=dict(d,ram_console=d["ram_console"].replace("action=1","slots=6 console=524288"))
        self.assertEqual(c.previous_console(bad,old),"mismatch")
        self.assertEqual(c.previous_console(d,new),"invalid_pair")
        self.assertEqual(c.previous_console(d,old.replace("0123","1111")),"mismatch")
        m=c.summary(d)
        self.assertTrue(m["ram_console_registered"])
        self.assertEqual(m["ram_bytes_delta"],130)
        for s in ("0123456789abcdef","aaaaaaaaaaaaaaaa","raw private line"):
            self.assertNotIn(s,json.dumps(m))
        d["ram_end"]=old
        self.assertNotIn("ram_bytes_written",c.summary(d))
        self.assertIsNone(c.ram_stats("token=0000000000000000 bytes=10"))
        self.assertFalse(c.summary({"consoles":"ramoops0 -W- (    p a)"})["ram_console_registered"])

    def test_preflight_is_not_boot_or_touch(self):
        r=c.summary({"boot_log":"zj-se13: guarded route rc=0\n"
            "zj-wlan: preflight dma_domain=0 msi=1 rails=-517,-517,-517 boot=0\n"
            "zj-wlan: preflight dma_domain=1 msi=1 rails=0,-19,0 boot=0\n",
            "ramoops":"console_size=0\nrecord_size=262144\n"})
        self.assertFalse(r["ramoops_console_allocated"])
        self.assertEqual(r["se13_route_rc"],0)
        self.assertEqual(r["wlan_preflight_last"],dict(dma_domain=1,msi=1,rfa_rc=0,xo_rc=-19,cx_mx_rc=0))
        self.assertNotIn("wlan0_present",r)
        self.assertNotIn("touch_stage",r)
        for key in ("ramoops_console_allocated","wlan_preflight_last","se13_route_rc"):
            self.assertNotIn(key,c.summary({"boot_log":"no match"}))

    def test_wp_runtime_is_not_a_vote(self):
        r=c.summary({"wpss_runtime":"state=offline\nstock_mdt=1\nlegacy=0\n",
                     "boot_log":"zj-arc: cx.lvl ready floor=6 count=8\nzj-arc: mx.lvl ready floor=8 count=11"})
        self.assertEqual(r["wpss_runtime"],dict(state="offline",stock_mdt=True,legacy_boot_node=False))
        self.assertEqual(r["arc_ready"]["mx"],dict(floor=8,count=11))
        self.assertEqual(r["arc_vote_seen"],[])
        r=c.summary({"wpss_runtime":"state=private\n","kernel":"zj-arc: cx.lvl active=6 sleep=6\nzj-arc: mx.lvl vote failed rc=-110"})
        self.assertIsNone(r["wpss_runtime"]["state"])
        self.assertEqual(r["arc_vote_seen"],["cx"])
        self.assertEqual(r["arc_vote_errors"],[("mx","-110")])

    def test_tx_retirement(self):
        r=c.summary({"boot_log":"zj-k9e TX page retired until reboot, iova=0x1000\n",
                     "kernel":"cmd dma tx failed, type=0x6, data0=0xa, len=4, ret=-110\n"
                              "panel-xiaomi-k9e ae94000.dsi.0: failed to enable backlight: -108\n"})
        self.assertEqual(r["panel_fault_markers"],dict(tx_retired=True,
                         dcs_0a_tx_timeout=True,backlight_shutdown=True))
        self.assertNotIn("0x1000",json.dumps(r))
        other=c.summary({"kernel":"zj-k9e: power_mode rc=-110\nother: failed to enable backlight: -108"})
        self.assertFalse(any(other["panel_fault_markers"].values()))

    def test_wpss_and_active_services(self):
        r=c.summary({"kernel":"zj-wpss: vdd_cx lacks ARC levels\nzj-wpss: vdd_other unavailable",
                     "service_states":"[init.svc.vendor.camera-provider-2-4]: [stopped]\n[init.svc.private]: [running]",
                     "crashes":"initializationComplete: status == HidlStatus::SUCCESS"})
        self.assertEqual(r["service_states"],{"vendor.camera-provider-2-4":"stopped"})
        self.assertEqual(r["wpss_supply_failures"],[("vdd_cx","lacks ARC levels")])
        self.assertEqual(r["bluetooth_hci_init_abort_count"],1)

    def test_v474(self):
        r=c.summary({"boot_log":"zj-k9e: power_mode rc=0 value=156\nzj-rtc: mappings=2 local=1\nzj-wpss: missing CX/MX proxy domains\n"})
        self.assertEqual(r["panel_mode_raw"],156)
        self.assertTrue(r["wpss_missing_proxy_domains"])
        self.assertEqual(r["rtc_mappings"],{"total":2,"local":1})
        for line in ("rc=-61 value=0","rc=0","rc=0 value=256"):
            self.assertNotIn("panel_mode_raw",c.summary({"kernel":"zj-k9e: power_mode "+line}))

    def test_usb_pairs(self):
        trace="hz=250 origin=4294967295 total=105\n0 0 suspend 0 x\n1 29 reset 0 x\n2 32 suspend 0 x\n4 35 reset 0 x\n"
        trace+="".join(f"{n} 37 done_in 0 x\n" for n in range(5,105))
        gaps="hz=250 origin=4294967295 rows=1\nstart=0 end=23938 ticks=23938 pending_in=2 irq=1 setup=1 reset=8 deltas=1,0,0 next=2 rc=0\n"
        report=c.summary({"trace":trace,"gaps":gaps})
        self.assertEqual(report["usb_suspend_reset_ms"],[[4,120]])
        self.assertEqual(report["usb_gaps"][0]["duration_ms"],95752)
        self.assertEqual(report["usb_gaps"][0]["start_ms"],4)
        self.assertEqual(c.summary({"gaps":gaps})["usb_gaps"],report["usb_gaps"])

    def test_v473(self):
        r=c.summary({"boot_log":"zj-rtc: observer map rc=-76\nzijin: control bind permission rc=-13 occupied=1 kernel_owner=1\n",
                     "wifi_layout":"signals_rc=0 smp2p_bound=1 qmp_bound=-6 rsc_bound=1 secret=42"})
        self.assertEqual(r["rtc_map_rc"],[-76])
        self.assertEqual(r["rtc_read_rc"],[])
        self.assertEqual(r["qrtr_control"],{"occupied":True,"kernel_owner":True})
        self.assertEqual(r["wifi_layout"],dict(signals_rc=0,smp2p_bound=1,qmp_bound=-6,rsc_bound=1))

    def test_early_registration(self):
        rtc="zj-rtc: observer registration rc=-1\n"
        for ring in ("",rtc):
            r=c.summary({"boot_log":rtc+"zijin: control bind permission rc=-13\n","kernel":ring})
            self.assertEqual(r["rtc_registration_rc"],[-1])
            self.assertEqual(r["qrtr_bind_errors"],[-13])

    def test_service_comparison(self):
        a="[init.svc_debug_pid.vendor.fps_hal]: [1108]\n[init.svc_debug_pid.time_daemon]: [7810]\n"
        r=c.summary({"pids_begin":a,"pids_end":a.replace("7810","7820"),
                     "kernel":"init: Service 'time_daemon' (pid 7810) exited with status 234\nzijin: control bind permission rc=-13\nzj-rtc: observer registration rc=-1",
                     "interfaces":"/dev/rtc0=0\n/dev/private=1\n",
                     "crashes":"Cmdline: com.android.bluetooth\nCmdline: com.android.bluetooth.other\n"})
        self.assertEqual(r["interfaces"],{"rtc0":False})
        self.assertEqual(r["qrtr_bind_errors"],[-13])
        self.assertEqual(r["rtc_registration_rc"],[-1])
        self.assertEqual(r["retained_init_exits"]["time_daemon"],{"exit":1,"signal":0})
        self.assertEqual(r["retained_crash_markers"]["bluetooth"],1)
        self.assertIsNone(r["pid_changed_between_samples"]["adbd"])
        self.assertTrue(r["pid_changed_between_samples"]["time_daemon"])
        self.assertFalse(r["pid_changed_between_samples"]["vendor.fps_hal"])
        self.assertNotIn("7810",json.dumps(r))

    def sample(self, fault=None, version=469):
        marker="private-marker@example.invalid"
        boot="12345678-1234-1234-1234-123456789abc"
        calls=0
        def fake(argv,timeout):
            nonlocal calls
            if argv[-1]==c.IDENTITY:
                calls+=1
                current=boot if calls==1 or fault!="reboot" else "0"*36
                return 0,f"zijin\n6.12.52-4k-v{version}-debug-r1+\n{current}\n0\n1 0\n".encode(),b""
            key=next(k for k,v in c.PROBES.items() if v==argv[-1])
            if key==fault:
                return -1,b"partial",b"error"
            line={
                "usb":"adb_done_in count=2 errors=0\nadb_done_out count=3 errors=1",
                "trace":"hz=250 total=1\n1 2 reset 0 x",
                "boot_log":"hz=250 end=42",
                "kernel":"[    0.000001] test",
                "android":"123.123 1000 x",
                "display":"ctl_err=1",
                "config":"CONFIG_DEBUG_INFO_DWARF5=y",
                "dynamic":"3",
                "fingerprint":"../../../bus/platform/drivers/zijin-goodix",
                "fp_transport":"opens=4 resets=2 subscriptions=1 irqs=3 delivered=2 open=1 enabled=1",
                "wifi_layout":"v=1 layout_rc=0 wpss_ref=1 msa_kib=12288 pas_built=0\ncx_corner=6 mx_corner=8 genpd_dt=0",
                "tracepoints":"ath11k:ath11k_log_err",
                "wifi_dt":"compatible=71636f6d2c77636e3637353000\nreg=17a1004000000000\nqcom,wlan-msa-fixed-region=00000035",
                "ramoops":"console_size=0\nrecord_size=262144",
                "gaps":"v=1 hz=250 origin=0 rows=1\nstart=4294967295 end=499 ticks=500 pending_in=2 irq=3 setup=1 reset=0 deltas=4,0,0 next=5 rc=-11",
            }.get(key,"test")
            if (key=="gaps" and fault=="truncated") or (key=="wifi_layout" and fault=="short_wifi"):
                line=line.splitlines()[0]
            if key=="dynamic":
                return 0,b"3\r\n",b""
            return 0,(line+"\n"+marker+"\n").replace("\n","\r\n").encode(),b""
        with tempfile.TemporaryDirectory() as tmp, patch.object(c,"run",fake), \
             patch.object(c.shutil,"which",return_value="adb"), \
             patch.object(c.sys,"argv",["collect.py","--out",tmp]),contextlib.redirect_stdout(io.StringIO()):
            rc=c.main()
            dest=next(Path(tmp).iterdir())
            with zipfile.ZipFile(dest/"share.zip") as z:
                self.assertEqual(z.namelist(),["report.json"])
                raw=z.read("report.json")
                self.assertNotIn(marker.encode(),raw)
                self.assertNotIn(boot.encode(),raw)
                self.assertEqual(raw,(dest/"report.json").read_bytes())
                return rc,json.loads(raw)

    def test_windows(self):
        rc,r=self.sample()
        self.assertEqual(rc,0)
        m=r["metrics"]
        self.assertTrue(m["wifi_resources"]["stock_binding"])
        self.assertTrue(m["wifi_resources"]["first_reg_size_zero"])
        self.assertTrue(m["wifi_resources"]["fixed_msa"])
        self.assertEqual(m["ramoops"]["console_size"],0)
        self.assertEqual(m["usb_gaps"][0]["rc"],-11)

    def test_wifi_layout(self):
        rc,r=self.sample(version=470)
        self.assertEqual(rc,0)
        self.assertEqual(r["metrics"]["wifi_layout"]["mx_corner"],8)
        self.assertEqual(self.sample("short_wifi",470)[0],2)
        self.assertEqual(self.sample("wifi_layout",470)[0],2)

    def test_fp_transport(self):
        rc,r=self.sample(version=471)
        self.assertEqual(rc,0)
        self.assertTrue(r["metrics"]["fingerprint_bound"])
        self.assertEqual(r["metrics"]["fp_transport"]["delivered"],2)
        self.assertEqual(self.sample("fp_transport",471)[0],2)
        self.assertEqual(self.sample(version=470)[1]["probes"]["fp_transport"],"not_applicable")

    def test_reboot(self):
        rc,r=self.sample("reboot")
        self.assertEqual(rc,2)
        self.assertEqual(r["metrics"],{})

    def test_timeout(self):
        rc,r=self.sample("kernel")
        self.assertEqual(rc,2)
        self.assertEqual(r["probes"]["kernel"],"timeout")

    def test_short_read(self):
        self.assertEqual(self.sample("truncated")[0],2)

    def test_wrap_and_writer(self):
        m=c.summary({"trace":"v=3 hz=250 origin=4294967295 total=3\r\n0 0 udc_none 1 valid=0\r\n2 1 reset 0 valid=0\r\n",
                     "tracepoints":"gadget:usb_gadget_connect\r\nrpm:rpm_resume\r\n",
                     "boot_log":"hz=250\nzj-se13: split_dma_rc=0 ring_ready=1 payload_ready=1 fifo_off=1"})
        self.assertTrue(m["events"][0]["init_writer"])
        self.assertEqual(m["events"][1]["boot_ms"],8)
        self.assertEqual(m["trace_rows_overwritten"],1)
        self.assertEqual(m["tracepoint_counts"]["gadget"],1)
        self.assertEqual(m["touch_engine"]["fifo_off"],1)


if __name__=="__main__":
    unittest.main()
