//! Consumes the full touch contact that wakes a sleeping/dimmed display.

pub const WakeTouchGate = struct {
    suppress_until_release: bool = false,

    pub fn suppressUntilRelease(self: *WakeTouchGate) void {
        self.suppress_until_release = true;
    }

    /// Returns true for every sample belonging to the wake contact, including
    /// its release. The next newly pressed contact is dispatched normally.
    pub fn consume(self: *WakeTouchGate, pressed: bool) bool {
        if (!self.suppress_until_release) return false;
        if (!pressed) self.suppress_until_release = false;
        return true;
    }
};

test "wake touch is suppressed through hold, movement, and release only" {
    var gate: WakeTouchGate = .{};
    var ui_actions: u8 = 0;
    var cnc_actions: u8 = 0;

    gate.suppressUntilRelease();
    for ([_]bool{ true, true, true, false }) |pressed| {
        if (gate.consume(pressed)) continue;
        ui_actions += 1;
        if (!pressed) cnc_actions += 1;
    }
    try @import("std").testing.expectEqual(@as(u8, 0), ui_actions);
    try @import("std").testing.expectEqual(@as(u8, 0), cnc_actions);

    // A fresh press/release after the wake contact is dispatched normally.
    for ([_]bool{ true, false }) |pressed| {
        if (gate.consume(pressed)) continue;
        ui_actions += 1;
        if (!pressed) cnc_actions += 1;
    }
    try @import("std").testing.expectEqual(@as(u8, 2), ui_actions);
    try @import("std").testing.expectEqual(@as(u8, 1), cnc_actions);
}

test "ordinary touch does not enter wake suppression" {
    var gate: WakeTouchGate = .{};
    try @import("std").testing.expect(!gate.consume(true));
    try @import("std").testing.expect(!gate.consume(false));
}
