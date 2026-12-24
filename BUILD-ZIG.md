# Zig build interface

Requires Zig 0.17.1. This stage keeps Wine's Autoconf, Make and code generators. Use the same compiler, dependencies and SDK environment as the existing Wine build.

```sh
zig build configure -Dbuild-dir=zig-component-build -Dconfigure-arg=--enable-win64
zig build -Dbuild-dir=zig-component-build -Djobs=4
zig build test -Dbuild-dir=zig-component-build
zig build install -Dbuild-dir=zig-component-build --prefix ./zig-out
```

Configuration is explicit and separate from compilation. Repeat -Dconfigure-arg for additional arguments. Configure runs autoreconf before the generated configure script. The standalone example is not a replacement for Proton's full paired Unix/Windows build configuration. In Proton, use its root Zig entry point to retain the pinned SDK and cross-toolchain flags.

Validated build graph configuration with zig build -h. Full Wine compilation through this adapter remains unverified. Native Zig compilation of Wine still requires ports of configure checks, makedep, widl, winebuild, resource processing and its generated interfaces.
