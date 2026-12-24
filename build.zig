const std = @import("std");
pub fn build(b: *std.Build) void {
    const jobs = b.option(u32, "jobs", "Component build parallelism") orelse 4;
    const output = b.option([]const u8, "build-dir", "Out-of-tree build directory") orelse "zig-component-build";
    const dir: std.Build.LazyPath = .{ .cwd_relative = b.pathResolve(&.{output}) };

    const mkdir = b.addSystemCommand(&.{ "mkdir", "-p", b.pathResolve(&.{output}) });
    const autoconf = b.addSystemCommand(&.{ "autoreconf", "-f" });
    autoconf.setCwd(b.path(""));
    const configure = b.addSystemCommand(&.{b.pathResolve(&.{"configure"})});
    configure.setCwd(dir);
    if (b.option([]const []const u8, "configure-arg", "Repeat for each argument to the component configure command")) |args| configure.addArgs(args);
    configure.step.dependOn(&mkdir.step);
    configure.step.dependOn(&autoconf.step);
    b.step("configure", "Generate Wine build files; pass configure options after --").dependOn(&configure.step);
    const make = b.addSystemCommand(&.{ "make", b.fmt("-j{d}", .{jobs}) });
    make.setCwd(dir);
    b.default_step = b.step("build", "Compile an explicitly configured Wine tree");
    b.default_step.dependOn(&make.step);
    const test_cmd = b.addSystemCommand(&.{ "make", b.fmt("-j{d}", .{jobs}), "test" });
    test_cmd.setCwd(dir);
    b.step("test", "Run Wine tests in the configured tree").dependOn(&test_cmd.step);
    const install = b.addSystemCommand(&.{ "make", "install" });
    install.addPrefixedDirectoryArg("prefix=", .{ .relative = .{ .base = .install_prefix, .sub_path = "" } });
    install.setCwd(dir);
    b.getInstallStep().dependOn(&install.step);
}
