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
cp zijin/v482.config "$out/.config"
args=(O="$out" ARCH=arm64 LLVM=1 LLVM_IAS=1 CURL_BIN=/bin/false KBUILD_BUILD_VERSION=47)
make "${args[@]}" olddefconfig
cmp zijin/v482.config "$out/.config"
make "${args[@]}" -j"$(nproc)" Image
sha256sum "$out/arch/arm64/boot/Image"
```

If `cmp` fails, inspect the config differences before continuing. Reduce the
job count on a memory-constrained host. The full [configuration](v482.config)
has SHA-256 `3ca29eb8ddacb7dcd1e1f5ba7a7896d9bd9bd909b79b3259f1f1c4a6d8881516`.
The small USB and hwlock fragments alone do not reproduce this configuration.

`CURL_BIN=/bin/false` disables the SukiSU release API queries in this build.
Git history, branch, host and timestamps can change the embedded version and
binary hash. Do not expect a byte-identical match to the original phone build.

The output is an ARM64 kernel `Image`, not an Android boot image. The test
phone also used existing device-specific boot and vendor resources. This is
not a generic GKI replacement or an installation guide.

The v481 and v482 builds reported three `modpost` section
mismatch warnings: two references from `__primary_switched`
to `__fdt_pointer` and one to `start_kernel`. They remain open for review.

## Display overlay check

With `dtc` and Python 3 installed, run `python3 zijin/check-overlay.py` from
the root. It compiles [the reconstructed DTS](zj_disp_overlay.dts) in memory
and checks every byte against `init/zj_overlay.c` (5,827 bytes).
The kernel consumes the C array, not the standalone DTS. The historical
`opp-200000000` node name is retained for this comparison; its actual
`opp-hz` value is 400 MHz. Equality does not verify that the runtime base
tree has every required symbol.

## v482 test artifact

The phone build came from `main` at `7c554b3f5eef31559581b2ba8dc8d916b94915d6`
before the documentation-only follow-up. The build used `-j12` and #47.
The full debug symbols stay in the local output directory (`vmlinux` and
`System.map`); the boot image is not a replacement for these files.

| File | SHA-256 on the build host |
| --- | --- |
| Unpacked build output `Image` | `ae9deed1317d06732776453122adda7ed79efa143e5eb07d4927e375643fe759` |
| `System.map` | `faea83fa01027eabaef2a809e20da349a7d178cd444c1360f858cc36f96630fd` |
| Compressed ramdisk from the matching boot image | `d1c452d7894913b617ea72822a62ab28bf046d7aafb6ad8ecebecfc32bc5fe54` |
| `boot-v482-debug-r1-47.img` | `d6e239efdc8b5e7ed2318ee3887c0618eb95842b9e06309d624a45ff1798303a` |

The device-specific packaging step reuses the matching 4,096-byte boot v4
header page (1,584-byte header, no boot signature) and gzip ramdisk. Only
the kernel length at offset 8 of the header is updated (little-endian u32).
In a copy of the ARM64 Image, `text_offset` at byte 8 changes from zero
to `0x80000` (little-endian u64). The header page, modified Image and
ramdisk are concatenated, each zero-padded to a 4,096-byte boundary.
This is not a full partition dump. No vendor image or firmware is built here.
Do not generalize this layout to other devices or ROMs.
