# Native Zig build

Requires Zig 0.17.1 on Linux x86-64 with GNU libc. Zig owns source selection, compilation, parser generation, linking and installation for the targets listed below. Make and Autoconf are not invoked.

    zig build --release=fast -j4
    zig build server-check winebuild-check widl-check --release=fast

Flex and Bison remain code generators. If absent from the host, pass -Dcodegen-sdk=<podman-image> to use them from a container. Validation used the pinned SteamRT4 SDK image documented by Proton. This option only runs the generators. Zig compiles their C output.

Built targets are wine, wineserver, winebuild, widl, wrc, makedep and the Unix ntdll library. The latter preserves Bsymbolic binding and the ntdll.so SONAME and links against the system GNU ABI unwinder. Override its path using -Dunwind-library=/path/to/libgcc_s.so.1. The checked Linux configuration matches the pinned original build. Other operating systems and CPU architectures are unsupported by this build.

The syscall table is generated in Zig from ntdll.spec and compared byte for byte with the pinned reference from Wine's original generator. The xan!Wine profiler now uses C11 atomics with the same memory ordering so Clang can compile it.

**The complete Wine runtime has not yet been migrated.** The Windows PE DLLs, Wayland/audio drivers, resource installation and additional architecture builds remain to be ported. These native artifacts alone are not a complete Wine installation. Existing Makefiles are retained as reference.

Validation includes tool startup, a private runtime using the new loader/server/ntdll, activated completion-port tests, FIFO and large packet values, invalid handles, timed/pending waits, APC and thread teardown. A native DXVK rendering probe passed on Wayland using inherited PE DLLs and drivers from the existing test runtime. No Steam installation was replaced.
