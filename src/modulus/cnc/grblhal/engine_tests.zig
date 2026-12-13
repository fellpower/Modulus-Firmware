//! grblHAL engine integration tests.

const std = @import("std");
const testing = std.testing;
const parser = @import("parser.zig");
const gh_session = @import("session.zig");
const engine_mod = @import("engine.zig");

const Engine = engine_mod.Engine;
const test_util = @import("../driver_test_util.zig");

test "cnc: engine connect to ready via banner" {
    var sent = std.ArrayListUnmanaged(u8).empty;
    defer sent.deinit(testing.allocator);

    var engine = Engine.init(test_util.appendSend(&sent, testing.allocator));
    engine.onConnect(0);
    engine.feed("GrblHAL 1.1f ['$' for help]\n", 0);
    try testing.expectEqual(@as(usize, 1), sent.items.len);
    try testing.expectEqual(@as(u8, 0x87), sent.items[0]); // full status, no $I+
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 0);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
}

test "cnc: engine classic grbl banner skips $I+ and goes ready on status" {
    var sent = std.ArrayListUnmanaged(u8).empty;
    defer sent.deinit(testing.allocator);

    var engine = Engine.init(test_util.appendSend(&sent, testing.allocator));
    engine.setProtocol(@import("../cnc_config.zig").Protocol.classic_grbl);
    engine.onConnect(0);
    engine.feed("Grbl 1.1f ['$' for help]\n", 0);
    try testing.expectEqual(@as(usize, 1), sent.items.len);
    try testing.expectEqual(@as(u8, '?'), sent.items[0]);
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 0);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
}

test "cnc: engine feed hold sends 0x82" {
    var last: [4]u8 = undefined;
    var last_len: usize = 0;
    const Ctx = struct {
        var buf: []u8 = undefined;
        var len: *usize = undefined;
        fn send(data: []const u8) bool {
            @memcpy(buf[0..data.len], data);
            len.* = data.len;
            return true;
        }
    };
    Ctx.buf = &last;
    Ctx.len = &last_len;

    var engine = Engine.init(Ctx.send);
    engine.sendFeedHold();
    try testing.expectEqual(@as(usize, 1), last_len);
    try testing.expectEqual(@as(u8, 0x82), last[0]);
}

test "cnc: engine response timeout disconnects" {
    var engine = Engine.init(null);
    engine.onConnect(0);
    engine.feed("GrblHAL 1.1f\n", 0);
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 100);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
    engine.last_response_ms = 1000;
    engine.poll(1000 + gh_session.response_timeout_ms);
    try testing.expectEqual(gh_session.SessionState.disconnected, engine.session());
}

test "cnc: engine first status report is the handshake (no banner, no $I+)" {
    var sent = std.ArrayListUnmanaged(u8).empty;
    defer sent.deinit(testing.allocator);
    var engine = Engine.init(test_util.appendSend(&sent, testing.allocator));
    engine.onConnect(0);
    engine.poll(0);
    engine.poll(gh_session.wait_banner_ms); // passive MPG stream: no banner, query instead
    try testing.expectEqual(gh_session.SessionState.querying, engine.session());
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", gh_session.wait_banner_ms);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
    try testing.expect(std.mem.indexOf(u8, sent.items, "$I") == null);
    try testing.expect(std.mem.indexOf(u8, sent.items, "$E") == null);
}

test "cnc: engine status report during wait_banner completes the handshake" {
    var engine = Engine.init(null);
    engine.onConnect(0);
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 10);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
}

test "cnc: engine handshake in alarm goes locked" {
    var engine = Engine.init(null);
    engine.onConnect(0);
    engine.feed("<Alarm:1|MPos:0.000,0.000,0.000|FS:0,0|A:>\n", 10);
    try testing.expectEqual(gh_session.SessionState.locked, engine.session());
}

fn countByte(items: []const u8, b: u8) usize {
    var n: usize = 0;
    for (items) |c| {
        if (c == b) n += 1;
    }
    return n;
}

test "cnc: engine polls only after 300 ms without a status report" {
    var sent = std.ArrayListUnmanaged(u8).empty;
    defer sent.deinit(testing.allocator);
    var engine = Engine.init(test_util.appendSend(&sent, testing.allocator));
    engine.onConnect(0);
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 0);
    sent.clearRetainingCapacity();

    // Someone else's reports every 100 ms: the pendant never polls.
    var t: u32 = 0;
    while (t < 1000) : (t += 100) {
        engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", t);
        engine.poll(t);
    }
    try testing.expectEqual(@as(usize, 0), countByte(sent.items, 0x80));

    // Reports stop: one poll once 300 ms have passed, not before.
    engine.poll(900 + gh_session.status_interval_ms - 1);
    try testing.expectEqual(@as(usize, 0), countByte(sent.items, 0x80));
    engine.poll(900 + gh_session.status_interval_ms);
    try testing.expectEqual(@as(usize, 1), countByte(sent.items, 0x80));
    // No second poll while the first can still be answered.
    engine.poll(900 + gh_session.status_interval_ms + 100);
    try testing.expectEqual(@as(usize, 1), countByte(sent.items, 0x80));
    engine.poll(900 + 2 * gh_session.status_interval_ms);
    try testing.expectEqual(@as(usize, 2), countByte(sent.items, 0x80));
}

test "cnc: engine polls every 100 ms in MPG mode" {
    var sent = std.ArrayListUnmanaged(u8).empty;
    defer sent.deinit(testing.allocator);
    var engine = Engine.init(test_util.appendSend(&sent, testing.allocator));
    engine.onConnect(0);
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0|MPG:1>\n", 0);
    try testing.expectEqual(gh_session.SessionState.mpg_blocked, engine.session());
    sent.clearRetainingCapacity();
    engine.poll(gh_session.status_interval_mpg_ms - 1);
    try testing.expectEqual(@as(usize, 0), countByte(sent.items, 0x80));
    engine.poll(gh_session.status_interval_mpg_ms);
    try testing.expectEqual(@as(usize, 1), countByte(sent.items, 0x80));
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0|MPG:0>\n", 150);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
}

test "cnc: engine polls every 100 ms in a tool change" {
    var sent = std.ArrayListUnmanaged(u8).empty;
    defer sent.deinit(testing.allocator);
    var engine = Engine.init(test_util.appendSend(&sent, testing.allocator));
    engine.onConnect(0);
    engine.feed("<Tool|MPos:0.000,0.000,0.000|FS:0,0>\n", 0);
    sent.clearRetainingCapacity();
    engine.poll(gh_session.status_interval_mpg_ms - 1);
    try testing.expectEqual(@as(usize, 0), countByte(sent.items, 0x80));
    engine.poll(gh_session.status_interval_mpg_ms);
    try testing.expectEqual(@as(usize, 1), countByte(sent.items, 0x80));

    // Jogging during the tool change stays fast.
    engine.feed("<Jog|MPos:0.000,0.000,0.000|FS:100,0>\n", 150);
    engine.poll(150 + gh_session.status_interval_mpg_ms);
    try testing.expectEqual(@as(usize, 2), countByte(sent.items, 0x80));

    // Back to Idle: normal interval again.
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 300);
    engine.poll(300 + gh_session.status_interval_mpg_ms);
    try testing.expectEqual(@as(usize, 2), countByte(sent.items, 0x80));
    engine.poll(300 + gh_session.status_interval_ms);
    try testing.expectEqual(@as(usize, 3), countByte(sent.items, 0x80));
}

test "cnc: engine setSendFn preserves session state" {
    var count_a: u32 = 0;
    var count_b: u32 = 0;
    const SendA = struct {
        var n: *u32 = undefined;
        fn send(_: []const u8) bool {
            n.* += 1;
            return true;
        }
    };
    const SendB = struct {
        var n: *u32 = undefined;
        fn send(_: []const u8) bool {
            n.* += 1;
            return true;
        }
    };
    SendA.n = &count_a;
    SendB.n = &count_b;

    var engine = Engine.init(SendA.send);
    engine.onConnect(100);
    engine.feed("GrblHAL 1.1f\n", 100);
    engine.poll(100);
    engine.feed("<Idle|MPos:0.000,0.000,0.000|FS:0,0>\n", 100);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());

    count_a = 0;
    count_b = 0;
    engine.setSendFn(SendB.send);
    try testing.expectEqual(gh_session.SessionState.ready, engine.session());
    engine.sendFeedHold();
    try testing.expectEqual(@as(u32, 0), count_a);
    try testing.expectEqual(@as(u32, 1), count_b);
}

test "cnc: engine drops oversize line and resets assembly" {
    var engine = Engine.init(null);
    engine.onConnect(0);
    const fill_len = parser.line_buf_max - 1;
    const long = "X" ** fill_len;
    engine.feed(long, 0);
    try testing.expectEqual(fill_len, engine.line_pos);
    engine.feed("Y", 0);
    try testing.expectEqual(@as(u32, 1), engine.lines_dropped);
    try testing.expectEqual(@as(usize, 0), engine.line_pos);
}
