# K9E: Android renders, the physical panel stays black

Historical comparison: these measurements are from **v462–v463**, not
the current debug build. See the [current status](../README.md) for updates.

**Question for reviewers:** on the working 5.4 path, does the first frame rely
on preserving the bootloader's panel state, or does the driver perform a full
reset and initialization? Which host-side timing value or trace would best
distinguish those paths on Yupik?

The test device is a Xiaomi Civi 1S (`zijin`, SM7325). The 6.12 target is a
1080 × 2400 command-mode K9E panel at 60 Hz with DSC 1.1, 10 bits per component,
8 compressed bits per pixel and a single 1080 × 12 slice per slice row.
The physical screen remained black even after Android reported boot completion
and wakefulness. The USB capture path could show the launcher.

## Two comparable observations

| Original run | Change under test | Flush / CTL callback / ping-pong callback | DMA sent / IRQ | PP timeout / FIFO events | Panel |
| --- | --- | --- | --- | --- | --- |
| v462, ~328 s | Vendor D-PHY strength and calibration at 831 MHz | 655 / 655 / 655 | 130 / 130 | 0 / 0 | Black |
| v463, ~317 s | Additionally program the 14-byte K9E PHY timing table | 670 / 670 / 670 | 131 / 131 | 0 / 0 | Black |

These are cumulative counters from two boots, not frame rates. On v463 the
128-byte DSC PPS submission returned 0. Selected PHY timing registers
(CTRL4/8/12/13) matched the target; CTRL3 was not independently read back.
The host clock-out timing was not changed by this experiment. DMA completion
does not establish that the panel accepted a packet, decoded DSC or emitted light.

## Where to look

1. [Panel driver](../drivers/gpu/drm/panel/panel-xiaomi-k9e.c):
   `k9e_prepare()` and `k9e_enable()`. The path requests 1.8 V, 1.23 V and
   3.0 V in sequence, then resets after host power-on. A successful request
   is not a voltage measurement. Check the live `mode_flags` assignment
   (`MIPI_DSI_MODE_LPM`), not the older EOT comment at the top.
2. [DSI host](../drivers/gpu/drm/msm/dsi/dsi_host.c) and
   [bridge ordering](../drivers/gpu/drm/msm/dsi/dsi_manager.c):
   compare `DSI_CLKOUT_TIMING_CTRL`, first transfer, grouped vendor commands,
   PPS and splash handoff against a known-good 5.4 boot.
3. [7 nm PHY](../drivers/gpu/drm/msm/dsi/phy/dsi_phy_7nm.c):
   `k9e_dphy_timing` is gated by the K9E DSC path, PHY configuration,
   controller 0 and 831 MHz bit clock. Do not generalize it to other panels.
4. [Embedded overlay](../init/zj_overlay.c) and
   [DPU command encoder](../drivers/gpu/drm/msm/disp/dpu1/dpu_encoder_phys_cmd.c):
   check the runtime topology and the meaning of completion events.

The tested line was v460 → v462 → v463. A separate v461 read experiment
timed out and quarantined the TX page; it is not an ancestor of v463.
Please keep DMA timeout protection intact. We need a safe way to establish
panel-side reception or bus turnaround, not another blind read retry.
