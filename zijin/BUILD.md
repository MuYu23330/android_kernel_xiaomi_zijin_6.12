# Building the review kernel

Use a native Linux filesystem with symlink support, a full checkout, and a
separate, new output directory. The tested toolchain is Android Clang
`clang-r547379` (Clang/LLD 20); put its `bin` directory first in `PATH`.
Install the usual kernel build tools including GNU make, a host compiler,
flex, bison, bc, Perl, Python 3 and development headers for OpenSSL and libelf.

From the repository root, in Bash:

```bash
set -euo pipefail
out="$(mktemp -d)"
cp zijin/v463.config "$out/.config"
args=(O="$out" ARCH=arm64 LLVM=1 LLVM_IAS=1 CURL_BIN=/bin/false KBUILD_BUILD_VERSION=28)
make "${args[@]}" olddefconfig
cmp zijin/v463.config "$out/.config"
make "${args[@]}" -j"$(nproc)" Image
sha256sum "$out/arch/arm64/boot/Image"
```

If `cmp` fails, inspect the config differences before continuing. Reduce the
job count on a memory-constrained host. The full [configuration](v463.config)
has SHA-256 `a7b8f63fbf60ace803ff1b723382e7ae4c0cf1508b505284e39f4188cb3ce25f`.
The small USB and hwlock fragments alone do not reproduce this configuration.

`CURL_BIN=/bin/false` disables the SukiSU release API queries in this build.
Git history, branch, host and timestamps can change the embedded version and
binary hash. Do not expect a byte-identical match to the original phone build.

The output is an ARM64 kernel `Image`, not an Android boot image. The test
phone also used existing device-specific boot and vendor resources. This is
not a generic GKI replacement or an installation guide.

The local review build completed with the same three `modpost` section
mismatch warnings as the phone build: two references from `__primary_switched`
to `__fdt_pointer` and one to `start_kernel`. They remain open for review.

## Display overlay check

With `dtc` and Python 3 installed, run `python3 zijin/check-overlay.py` from
the root. It compiles [the reconstructed DTS](zj_disp_overlay.dts) in memory
and checks every byte against `init/zj_overlay.c` (5,827 bytes on v463).
The kernel consumes the C array, not the standalone DTS. The historical
`opp-200000000` node name is retained for this comparison; its actual
`opp-hz` value is 400 MHz. Equality does not verify that the runtime base
tree has every required symbol.
