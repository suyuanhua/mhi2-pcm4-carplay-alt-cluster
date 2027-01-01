#!/usr/bin/env bash
# Rebuild btstack_graft.bin from private/gpl-work/hook-tree/wireless/graft
# and patch stock MU1101 btstack using gpl-source/patchers/btstack_patcher_pcm4_mu1476.py.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

[ -d "$GPL_WORKDIR/hook-tree/wireless/graft" ] || bash "$REPO_ROOT/local-mu1101/assemble-gpl.sh"
STOCK_BT="$STOCK_MU1101_DIR/btstack"
[ -f "$STOCK_BT" ] || { echo "Missing stock btstack: $STOCK_BT" >&2; exit 1; }

OUT_DIR="$GPL_WORKDIR/btstack-out"
mkdir -p "$OUT_DIR"

docker run --rm --platform=linux/amd64 \
  -v "$GPL_WORKDIR/hook-tree/wireless/graft":/graft:ro \
  -v "$REPO_ROOT/gpl-source/patchers":/patchers:ro \
  -v "$STOCK_BT":/stock_btstack:ro \
  -v "$OUT_DIR":/out \
  "$QNX_RUST_IMAGE" sh -c '
set -e
CC=/opt/qnx650/host/linux/x86/usr/bin/arm-unknown-nto-qnx6.5.0eabi-gcc
LD=/opt/rustup/toolchains/nightly-2026-07-21-x86_64-unknown-linux-gnu/lib/rustlib/x86_64-unknown-linux-gnu/bin/gcc-ld/ld.lld
cat > /tmp/graft_dynamic.ld << "EOF"
PHDRS { blob PT_LOAD FLAGS(5); dyn PT_DYNAMIC FLAGS(6); }
SECTIONS {
  . = 0x0;
  .graft : { KEEP(*(.graft.header)) *(.text*) *(.rodata*) *(.data*) *(.got*) } :blob
  .dynamic : { *(.dynamic) } :dyn
  .rel.dyn : { *(.rel.dyn) }
  .dynsym : { *(.dynsym) }
  .dynstr : { *(.dynstr) }
  .hash : { *(.hash) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.eh_frame*) *(.comment*) *(.note*) }
}
EOF
CFLAGS="-march=armv7-a -marm -O2 -ffreestanding -fno-builtin -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-stack-protector -fPIC -fvisibility=hidden -DMHI2Q_GRAFT_DYNAMIC"
$CC $CFLAGS -c /graft/graft.c -o /tmp/graft.o
$CC $CFLAGS -c /graft/eir.c -o /tmp/eir.o
$LD -m armelf -shared -Bsymbolic --no-undefined --hash-style=sysv -T /tmp/graft_dynamic.ld /tmp/graft.o /tmp/eir.o -o /tmp/graft_dyn.elf
python3 - << "PYEOF"
import hashlib, json, struct
from pathlib import Path
raw = Path("/tmp/graft_dyn.elf").read_bytes()
e_shoff = struct.unpack_from("<I", raw, 32)[0]
e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", raw, 46)
shdrs = [struct.unpack_from("<10I", raw, e_shoff + i * e_shentsize) for i in range(e_shnum)]
shstr = raw[shdrs[e_shstrndx][4]:shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]
secs = {shstr[sh[0]:shstr.find(b"\x00", sh[0])].decode("ascii", "replace"): sh for sh in shdrs}
bss_sz = secs.get(".bss", [0]*6)[5]
assert bss_sz == 0, f"unexpected non-empty .bss: {bss_sz}"
gsec = secs[".graft"]
blob = bytearray(raw[gsec[4]:gsec[4] + gsec[5]])
symsec = secs[".symtab"]
strsec = shdrs[symsec[6]]
strtab = raw[strsec[4]:strsec[4] + strsec[5]]
syms = {}
undef = []
for off in range(symsec[4], symsec[4] + symsec[5], symsec[9]):
    ni, val, sz, info, other, shndx = struct.unpack_from("<IIIBBH", raw, off)
    nm = strtab[ni:strtab.find(b"\x00", ni)].decode("ascii", "replace")
    if not nm: continue
    if shndx == 0: undef.append(nm)
    else: syms[nm] = val
assert not undef, f"unresolved symbols: {undef}"
relocs = []
if ".rel.dyn" in secs:
    rsec = secs[".rel.dyn"]
    for off in range(rsec[4], rsec[4] + rsec[5], 8):
        r_off, r_info = struct.unpack_from("<II", raw, off)
        assert (r_info & 0xff) == 23, f"unsupported reloc {r_info & 0xff}"
        relocs.append(r_off)
assert bytes.fromhex("35 11 1c ec 88 43 48 cd 41 40 a2 97 27 57 5d 50 bf 1f d3") in blob, "CarPlay SDP UUID missing"
assert bytes.fromhex("35 11 1c 4d e1 7a 00 52 cb 11 e6 bd f4 08 00 20 0c 9a 66") in blob, "AA SDP UUID missing"
assert bytes.fromhex("d3 1f bf 50 5d 57 27 97 a2 40 41 cd 48 43 88 ec") in blob, "CarPlay EIR UUID missing"
struct.pack_into("<IIII", blob, 16, syms["graft_hook"], syms["graft_eir_hook"], syms["graft_hook_resume_lit"], syms["graft_eir_resume_lit"])
Path("/out/btstack_graft.bin").write_bytes(blob)
meta = {
    "magic": "BTGX",
    "abi_version": 2,
    "size": len(blob),
    "sha256": hashlib.sha256(blob).hexdigest(),
    "state_bytes": 0x20000,
    "hook_entry_off": syms["graft_hook"],
    "eir_entry_off": syms["graft_eir_hook"],
    "hook_resume_off": syms["graft_hook_resume_lit"],
    "eir_resume_off": syms["graft_eir_resume_lit"],
    "relocs": sorted(relocs),
}
Path("/out/btstack_graft.json").write_text(json.dumps(meta, indent=2, sort_keys=True) + "\n")
print("Built btstack_graft.bin:", meta["size"], "bytes,", len(relocs), "relocs, sha256=", meta["sha256"][:16])
PYEOF
python3 /patchers/btstack_patcher_pcm4_mu1476.py patch /out /stock_btstack /out/btstack
'
ls -lh "$OUT_DIR/btstack"
shasum -a 256 "$OUT_DIR/btstack"
