# Building the review kernel

Use a native Linux filesystem with symlink support, a full kernel checkout,
and a separate, new output directory.
Install the usual kernel build tools including GNU make, a host compiler,
flex, bison, bc, Perl, Python 3 and development headers for OpenSSL and libelf.

## Tested toolchain

Both the phone build and the review build used Android Clang `r547379`
(Android build `13174946`, Clang/LLD 20.0.0) on Linux x86-64, targeting ARM64.
The [AOSP prebuilt directory](https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+/70a12c4fe88940ab2b0e6d763492dffa2f07e15a/clang-r547379/)
is pinned below. The LLVM source revision printed by the tools is
`b718bcaf8c198c82f3021447d943401e3ab5bd54`, not the prebuilt Git revision.

In Bash, choose a **new directory outside the kernel checkout**. Skip the
download if you already have the matching toolchain. The checkout can be
large, especially if the server does not support partial clones.

```bash
set -euo pipefail
tc="$HOME/zijin-clang-r547379"
rev=70a12c4fe88940ab2b0e6d763492dffa2f07e15a
mkdir "$tc"
git -C "$tc" init
git -C "$tc" remote add origin https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86
git -C "$tc" sparse-checkout init --cone
git -C "$tc" sparse-checkout set clang-r547379
git -C "$tc" fetch --depth=1 --filter=blob:none origin "$rev"
git -C "$tc" checkout --detach FETCH_HEAD
test "$(git -C "$tc" rev-parse HEAD)" = "$rev"
```

In the same shell, set `tc` to the parent of `clang-r547379` if using an
existing installation. Check the wrapper, compiler and linker before building:

```bash
export PATH="$tc/clang-r547379/bin:$PATH"
(
  cd "$tc/clang-r547379"
  sha256sum -c <<'SHA256'
55d80d777d85327543868817fb836231691eae2e13030ab31a01a769a820bf2f  bin/clang
2eb8b55ffe997c48a38ab82f3d3ca58710cd6e410d9c9cbc5875d75ba30c7dc6  bin/clang-20
ce93e8027f5d8bccf2ba76e608f5785ae2aa40fb7514c6276941b81c535fcb8c  bin/ld.lld
SHA256
)
clang --version
ld.lld --version
```

## Build the kernel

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
