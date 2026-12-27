const std = @import("std");
const httpz = @import("httpz");

pub fn main() !void {
    var gpa = std.heap.GeneralPurposeAllocator(.{}){};
    const allocator = gpa.allocator();

    var port: u16 = 8080;
    if (std.posix.getenv("PORT")) |p| {
        port = std.fmt.parseInt(u16, p, 10) catch 8080;
    }

    var server = try httpz.Server(void).init(allocator, .{
        .port = port,
        .address = "127.0.0.1",
    }, {});
    defer server.deinit();

    var router = try server.router(.{});
    router.get("/plaintext", plaintext, .{});
    router.get("/json", json, .{});

    try server.listen();
}

fn plaintext(_: *httpz.Request, res: *httpz.Response) !void {
    res.content_type = .TEXT;
    res.body = "Hello, World!";
}

fn json(_: *httpz.Request, res: *httpz.Response) !void {
    res.content_type = .JSON;
    res.body = "{\"message\":\"Hello, World!\"}";
}
