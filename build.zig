const std = @import("std");
const sources = @import("build/sources.zig");
const syscalls = @import("build/syscalls.zig");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    if (target.result.os.tag != .linux or target.result.cpu.arch != .x86_64)
        @panic("xan!Wine native Zig builds currently support Linux x86-64");
    const optimize = b.standardOptimizeOption(.{ .preferred_optimize_mode = .ReleaseFast });
    const codegen_sdk = b.option([]const u8, "codegen-sdk", "Optional Podman SDK image containing flex and bison");
    const config = b.addWriteFiles();
    _ = config.add("config.h", @embedFile("build/config-linux-x86_64.h"));
    const native = b.step("tools", "Compile Wine code generators directly with Zig");
    inline for (.{ "winebuild", "widl", "wrc", "makedep", "wine" }) |name| {
        const module = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
        configure(b, module, config.getDirectory());
        module.addIncludePath(b.path("tools/" ++ name));
        if (comptime std.mem.eql(u8, name, "wine")) {
            module.addCSourceFile(.{ .file = b.path("tools/wine/wine.c"), .flags = &.{ "-std=gnu11", "-fwrapv" } });
        } else if (comptime std.mem.eql(u8, name, "makedep")) {
            module.addCSourceFile(.{ .file = b.path("tools/makedep.c"), .flags = &.{ "-std=gnu11", "-fwrapv" } });
        } else {
            module.addCSourceFiles(.{ .files = @field(sources, name), .flags = &.{ "-std=gnu11", "-fwrapv" } });
        }
        if (comptime std.mem.eql(u8, name, "widl") or std.mem.eql(u8, name, "wrc")) {
            module.addIncludePath(b.path("tools/wrc"));
            const generated = b.addWriteFiles();
            inline for (.{ "parser", "ppy" }) |grammar| {
                const parent = if (comptime std.mem.eql(u8, grammar, "ppy")) "wrc" else name;
                const run = generator(b, "bison", codegen_sdk);
                run.addArg("-o");
                const c_file = run.addOutputFileArg(grammar ++ ".tab.c");
                const h_file = run.addPrefixedOutputFileArg("--defines=", grammar ++ ".tab.h");
                run.addFileArg(b.path("tools/" ++ parent ++ "/" ++ grammar ++ ".y"));
                _ = generated.addCopyFile(h_file, grammar ++ ".tab.h");
                module.addCSourceFile(.{ .file = c_file, .flags = &.{ "-std=gnu11", "-fwrapv" } });
            }
            inline for (.{ "parser", "ppl" }) |lexer| {
                const parent = if (comptime std.mem.eql(u8, lexer, "ppl")) "wrc" else name;
                const run = generator(b, "flex", codegen_sdk);
                const c_file = run.addPrefixedOutputFileArg("-o", lexer ++ ".yy.c");
                run.addFileArg(b.path("tools/" ++ parent ++ "/" ++ lexer ++ ".l"));
                module.addCSourceFile(.{ .file = c_file, .flags = &.{ "-std=gnu11", "-fwrapv" } });
            }
            module.addIncludePath(generated.getDirectory());
        }
        const exe = b.addExecutable(.{ .name = name, .root_module = module });
        const install = b.addInstallArtifact(exe, .{});
        native.dependOn(&install.step);
        if (comptime std.mem.eql(u8, name, "winebuild") or std.mem.eql(u8, name, "widl")) {
            const check = b.addRunArtifact(exe);
            check.addArg(if (comptime std.mem.eql(u8, name, "widl")) "-V" else "--version");
            b.step(name ++ "-check", "Check the native tool starts").dependOn(&check.step);
        }
    }

    const ntdll_module = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true, .pic = true });
    configure(b, ntdll_module, config.getDirectory());
    const runtime_config = b.addWriteFiles();
    const syscall_header = syscalls.generate(b, @embedFile("dlls/ntdll/ntdll.spec"));
    if (!std.mem.eql(u8, syscall_header, @embedFile("build/ntsyscalls.h"))) {
        const reference = @embedFile("build/ntsyscalls.h");
        var i: usize = 0;
        while (i < @min(reference.len, syscall_header.len) and reference[i] == syscall_header[i]) : (i += 1) {}
        std.debug.panic("Syscall table mismatch at {d}: generated={s} reference={s}", .{ i, syscall_header[i..@min(i + 100, syscall_header.len)], reference[i..@min(i + 100, reference.len)] });
    }
    _ = runtime_config.add("ntsyscalls.h", syscall_header);
    const version_c = runtime_config.add("version.c", "const char wine_build[] = \"xan!Wine 11.0 (Staging)\";\n");
    ntdll_module.addIncludePath(runtime_config.getDirectory());
    ntdll_module.addIncludePath(b.path("dlls/ntdll"));
    ntdll_module.addCMacro("SYSTEMDLLPATH", "\"\"");
    ntdll_module.addCMacro("_NTSYSTEM_", "1");
    ntdll_module.addCMacro("_ACRTIMP", "");
    ntdll_module.addCMacro("WINBASEAPI", "");
    ntdll_module.addCSourceFiles(.{ .files = sources.ntdll_unix, .flags = &.{ "-std=gnu11", "-fwrapv", "-fno-strict-aliasing", "-fno-stack-protector", "-fvisibility=hidden", "-Wno-error=pragma-pack", "-Wno-error=tautological-pointer-compare", "-Wno-error=incompatible-pointer-types-discards-qualifiers" } });
    ntdll_module.addCSourceFile(.{ .file = version_c, .flags = &.{} });
    const ntdll_object = b.addObject(.{ .name = "ntdll-unix", .root_module = ntdll_module });
    const link = b.addSystemCommand(&.{ b.graph.zig_exe, "build-lib", "-dynamic", "-Bsymbolic", "-fsoname=ntdll.so", "-lc" });
    link.addFileArg(ntdll_object.getEmittedBin());
    const unwind = b.option([]const u8, "unwind-library", "Path to the system GNU ABI unwind library") orelse "/usr/lib/libgcc_s.so.1";
    link.addFileArg(.{ .cwd_relative = unwind });
    const linked = link.addPrefixedOutputFileArg("-femit-bin=", "ntdll.so");
    const ntdll_install = b.addInstallFile(linked, "lib/ntdll.so");
    const ntdll_step = b.step("ntdll-unix", "Compile and link the Unix ntdll library directly with Zig");
    ntdll_step.dependOn(&ntdll_install.step);
    b.getInstallStep().dependOn(ntdll_step);

    const server_module = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
    configure(b, server_module, config.getDirectory());
    server_module.addCSourceFiles(.{ .files = sources.server, .flags = &.{ "-std=gnu11", "-fwrapv" } });
    const server = b.addExecutable(.{ .name = "wineserver", .root_module = server_module });
    const server_install = b.addInstallArtifact(server, .{});
    const server_step = b.step("server", "Compile wineserver directly with Zig");
    server_step.dependOn(&server_install.step);
    b.getInstallStep().dependOn(native);
    b.getInstallStep().dependOn(server_step);
    const version = b.addRunArtifact(server);
    version.addArg("--version");
    b.step("server-check", "Check the native server starts").dependOn(&version.step);
}

fn configure(b: *std.Build, module: *std.Build.Module, config: std.Build.LazyPath) void {
    module.addIncludePath(config);
    module.addIncludePath(b.path("include"));
    module.addIncludePath(b.path("tools"));
    module.addCMacro("__WINESRC__", "1");
    module.addCMacro("WINE_UNIX_LIB", "1");
    module.addCMacro("BINDIR", "\"/usr/bin\"");
    module.addCMacro("LIBDIR", "\"/usr/lib\"");
    module.addCMacro("INCLUDEDIR", "\"/usr/include/wine\"");
    module.addCMacro("DATADIR", "\"/usr/share\"");
}

fn generator(b: *std.Build, name: []const u8, sdk: ?[]const u8) *std.Build.Step.Run {
    if (sdk) |image| {
        const root = std.Io.Dir.cwd().realPathFileAlloc(b.graph.io, ".", b.allocator) catch @panic("Cannot resolve build root");
        return b.addSystemCommand(&.{ "podman", "run", "--rm", "--network=none", "-v", b.fmt("{s}:{s}:rw", .{ root, root }), "-w", root, image, name });
    }
    return b.addSystemCommand(&.{name});
}
