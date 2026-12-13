//! CNC driver poll interval, connect defaults, envelope sync queue.

const std = @import("std");
const cnc_config = @import("cnc_config.zig");
const cnc_state = @import("cnc_state.zig");
const envelope = @import("envelope.zig");
const settings_keys = @import("../core/settings_keys.zig");
const driver_ops = @import("driver_ops.zig");
const gating = @import("driver_gating.zig");

pub fn syncLine(drv: anytype, idx: u8) []const u8 {
    return drv.sync_lines[idx][0..drv.sync_line_lens[idx]];
}

pub fn advanceSyncQueue(drv: anytype) void {
    if (!drv.sync_pending) return;
    if (drv.sync_line_next >= drv.sync_line_count) {
        drv.sync_pending = false;
        return;
    }
    driver_ops.sendGcodeClamped(drv, syncLine(drv, drv.sync_line_next));
    drv.sync_line_next += 1;
    if (drv.sync_line_next >= drv.sync_line_count) drv.sync_pending = false;
}

pub fn onRxProcessed(drv: anytype) void {
    if (drv.settings_dump.complete or drv.settings_dump.failed) {
        drv.engine.setSettingsDump(null);
    }
    if (drv.sync_pending and drv.engine.lastEventIsOk()) {
        advanceSyncQueue(drv);
    }
}

pub fn applyPollInterval(drv: anytype, tick_ms: u32) void {
    if (!drv.poll_interval_loaded or tick_ms -% drv.poll_interval_reload_ms >= 1000) {
        if (drv.store) |s| {
            drv.poll_interval_cached =
                std.math.clamp(s.getU16(settings_keys.cnc_poll, 100), 100, 2000);
        }
        drv.poll_interval_loaded = true;
        drv.poll_interval_reload_ms = tick_ms;
    }
    var ms = drv.poll_interval_cached;
    const st = drv.engine.status().state;
    if (st == .jog or st == .run) ms = @min(ms, 100);
    drv.engine.setPollInterval(ms);
}

