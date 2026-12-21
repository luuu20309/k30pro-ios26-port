from hashlib import sha256
from pathlib import Path
import gzip
import importlib.util
import json
import re
import runpy
import shlex
import struct
import subprocess

stage = Path(__file__).resolve().parent
out = stage.parent
workspace = out.parent.parent
repo = Path("/Volumes/SSD/Users/luuu/Documents/Codex/2026-12-09/ban/work/star-ios26-port")
project = repo.parent
obj = project / "xnu-build/obj/RELEASE_ARM64_BCM2837"
xnu_deps = "/Volumes/SSD/Codex-K30Pro-iOS26/xnu-deps"
old_deps = "/Volumes/\u6570\u636e/\u6587\u6863/deepseek-harness/default-workspace/hakios/xnu-deps"

baseline_dir = workspace / "outputs/lmi-pac-percpu"
baseline = baseline_dir / "boot-lmi-ios26-gpu-670-async-pac-percpu.img"
profile = baseline_dir / "build/candidate"

spec = importlib.util.spec_from_file_location("boot", project / "upstream/lmi-loader/repack_boot.py")
boot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot)
kalloc = runpy.run_path(str(repo / "star-tools/scripts/stage8-kalloc-backfill.py"))


def remap_path(text: str) -> str:
    text = text.replace(old_deps, xnu_deps)
    if text.startswith("/Users/luuu/"):
        text = "/Volumes/SSD" + text
    elif "/Users/luuu/" in text and "/Volumes/SSD/Users/luuu/" not in text:
        text = text.replace("/Users/luuu/", "/Volumes/SSD/Users/luuu/")
    return text


def run(args, cwd, log):
    with log.open("wb") as stream:
        result = subprocess.run(args, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        raise SystemExit(f"Command failed ({result.returncode}): {args[0]}\n{log.read_text(errors='replace')[-5000:]}")


def compile_object(original, folder, source=None):
    record, _ = json.JSONDecoder().raw_decode(Path(str(original) + ".json").read_text())
    args = [remap_path(a) for a in record["arguments"]]
    prev_source = remap_path(record["file"])
    if source is not None:
        args[args.index(prev_source)] = str(source)
        args.extend(["-iquote", str(Path(prev_source).parent)])
    target = folder / original.name
    args[args.index("-o") + 1] = str(target)
    run(args, remap_path(record["directory"]), folder / (target.name + ".log"))
    return target


def compile_extra(template_obj, folder, source, out_name):
    record, _ = json.JSONDecoder().raw_decode(Path(str(template_obj) + ".json").read_text())
    args = [remap_path(a) for a in record["arguments"]]
    prev_source = remap_path(record["file"])
    args[args.index(prev_source)] = str(source)
    args.extend(["-I", str(Path(source).parent), "-I", str(repo / "bsd"), "-Wno-error"])
    target = folder / out_name
    args[args.index("-o") + 1] = str(target)
    run(args, remap_path(record["directory"]), folder / (out_name + ".log"))
    return target


def link(directory, objects):
    directory.mkdir(exist_ok=True)
    filelist = directory / "objects.filelist"
    filelist.write_text("".join(f"{path}\n" for path in objects))
    kernel_unstripped = directory / "kernel.unstripped"
    flags = [remap_path(f) for f in shlex.split((obj / ".LDFLAGS").read_text().replace(chr(0), ""))]
    archives = [remap_path(a) for a in shlex.split((obj / "mach.release.bcm2837.link/mach.release.bcm2837.linkarchives").read_text())]
    run([*flags, "-filelist", str(filelist), "lastkerneldataconst.o", "lastkernelconstructor.o",
         "nonlto.o", "version.o", "-o", str(kernel_unstripped), *archives], obj, directory / "link.log")
    kernel = directory / "kernel"
    run(["xcrun", "strip", "-S", "-x", "-o", str(kernel), str(kernel_unstripped)], obj, directory / "strip.log")
    return kernel


def macho_commands(content):
    offset = 32
    for _ in range(struct.unpack_from("<I", content, 16)[0]):
        command, size = struct.unpack_from("<II", content, offset)
        assert size >= 8 and offset + size <= len(content)
        yield command, offset
        offset += size


def allocator_values(kernel, source):
    measured = kalloc["measured"]
    read_source = kalloc["read_source"]
    measured.__globals__["KERNEL"] = str(kernel)
    read_source.__globals__["KALLOC"] = str(source)
    text, have = read_source()
    want = measured()
    return text, have, want


data = baseline.read_bytes()
assert sha256(data).hexdigest() == "7bf0af966398366a21bb80eb163a894ebc722b44a25b92db86b5bf0f24bea7d2"
header, parts = boot.parse_image(data)
firmware, entries, dtb = boot.split_kernel(parts[0])
assert [name for name, _ in entries] == [b"kernel", b"ramdisk"]
assert (profile / "kernel").read_bytes() == entries[0][1]

objects = [Path(remap_path(value)) for value in (profile / "objects.filelist").read_text().splitlines()]
assert all(p.exists() for p in objects), [str(p) for p in objects if not p.exists()][:5]

candidate = stage / "candidate"
candidate.mkdir(exist_ok=True)

pe_source = candidate / "pe_init.c"
args_end = "lmi_gpu_dcvs=7 lmi_gpu_async=1 pac_stats_percpu=1"
new_option = " pac_patch=15 pac_patch_delay=15 pac_patch_budget=0 fb_filter=2 fb_threads=4 lmi_wifi=1"
source = (profile / "pe_init.c").read_text()
assert source.count(args_end) == 1
source = source.replace(args_end, args_end + new_option)
assert source.count("fbwidth=0 fbheight=0") == 2
source = source.replace("fbwidth=0 fbheight=0", "fbwidth=1125 fbheight=2436")
dt_patch_helper = '''static int
lmi_patch_dt_prop(DTEntry entry, const char *name, const void *val, unsigned int val_len)
{
	void const *prop = NULL;
	unsigned int prop_size = 0;

	if (kSuccess == SecureDTGetProperty(entry, name, &prop, &prop_size) &&
	    prop != NULL && prop_size >= val_len) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-qual"
		void *dst = (void *)prop;
#pragma clang diagnostic pop
		bzero(dst, prop_size);
		bcopy(val, dst, val_len);
		return 1;
	}
	return 0;
}

int lmi_dt_patched_count = 0;

static void
lmi_patch_device_identity_v57(void)
{
	DTEntry entry;
	static const char compat_v57[] = "V57AP\\0iPhone18,3\\0AppleARM";
	uint32_t chip_id = 0x8150;
	uint32_t board_id = 0x08;
	int patched = 0;

	if (kSuccess == SecureDTFindEntry("name", "device-tree", &entry)) {
		patched += lmi_patch_dt_prop(entry, "target-type", "V57", 4);
		patched += lmi_patch_dt_prop(entry, "target-sub-type", "V57AP", 6);
		patched += lmi_patch_dt_prop(entry, "compatible", compat_v57, sizeof(compat_v57));
		patched += lmi_patch_dt_prop(entry, "model", "iPhone18,3", 11);
		patched += lmi_patch_dt_prop(entry, "platform-name", "t8150", 6);
		patched += lmi_patch_dt_prop(entry, "model-number", "MG6K4", 6);
		patched += lmi_patch_dt_prop(entry, "regulatory-model-number", "A3258", 6);
	}
	if (kSuccess == SecureDTLookupEntry(NULL, "/chosen", &entry)) {
		patched += lmi_patch_dt_prop(entry, "chip-id", &chip_id, sizeof(chip_id));
		patched += lmi_patch_dt_prop(entry, "board-id", &board_id, sizeof(board_id));
	}
	if (kSuccess == SecureDTLookupEntry(NULL, "/product", &entry)) {
		patched += lmi_patch_dt_prop(entry, "product-name", "iPhone17", 9);
		patched += lmi_patch_dt_prop(entry, "product-description", "iPhone17", 9);
	}
	lmi_dt_patched_count = patched;
}

void
PE_init_platform(boolean_t vm_initialized, void *args)'''
assert source.count("void\nPE_init_platform(boolean_t vm_initialized, void *args)") == 1
source = source.replace("void\nPE_init_platform(boolean_t vm_initialized, void *args)", dt_patch_helper, 1)
dt_init_call = "\t\tSecureDTInit(PE_state.deviceTreeHead, PE_state.deviceTreeSize);\n\t\tpe_identify_machine(boot_args_ptr);"
assert source.count(dt_init_call) == 1
source = source.replace(dt_init_call, "\t\tSecureDTInit(PE_state.deviceTreeHead, PE_state.deviceTreeSize);\n\t\tlmi_patch_device_identity_v57();\n\t\tpe_identify_machine(boot_args_ptr);", 1)
pe_source.write_text(source)

sleh_orig = obj / "osfmk/RELEASE/sleh.o"
gpu_orig = obj / "bsd/RELEASE/lmi-gpu-desktop.o"
ufs_orig = obj / "bsd/RELEASE/annibale_ufs.o"
vfs_orig = obj / "bsd/RELEASE/vfs_syscalls.o"
apfs_orig = obj / "bsd/RELEASE/apfs_vnops.o"
exec_orig = obj / "bsd/RELEASE/kern_exec.o"
stubs_orig = obj / "bsd/RELEASE/star_platform_stubs.o"
input_orig = obj / "bsd/RELEASE/annibale_input.o"
buttons_orig = obj / "bsd/RELEASE/lmi_buttons.o"
pwrsrc_orig = obj / "iokit/RELEASE/IOPMPowerSource.cpo"
netstack_orig = obj / "iokit/RELEASE/MiniIONetworkStack.cpo"
pe_orig = obj / "pexpert/RELEASE/pe_init.o"
kalloc_orig = obj / "osfmk/RELEASE/kalloc.o"

old_sleh = [p for p in objects if p.name == "sleh.o"]
old_gpu = [p for p in objects if p.name == "lmi-gpu-desktop.o"]
old_ufs = [p for p in objects if p.name == "annibale_ufs.o"]
old_vfs = [p for p in objects if p.name == "vfs_syscalls.o"]
old_apfs = [p for p in objects if p.name == "apfs_vnops.o"]
old_exec = [p for p in objects if p.name == "kern_exec.o"]
old_stubs = [p for p in objects if p.name == "star_platform_stubs.o"]
old_input = [p for p in objects if p.name == "annibale_input.o"]
old_buttons = [p for p in objects if p.name == "lmi_buttons.o"]
old_pwrsrc = [p for p in objects if p.name == "IOPMPowerSource.cpo"]
old_pe = [p for p in objects if p.name == "pe_init.o"]
old_kalloc = [p for p in objects if p.name == "kalloc.o"]
assert len(old_sleh) == 1 and len(old_gpu) == 1 and len(old_ufs) == 1 and len(old_vfs) == 1 and len(old_apfs) == 1 and len(old_exec) == 1 and len(old_stubs) == 1 and len(old_input) == 1 and len(old_buttons) == 1 and len(old_pwrsrc) == 1 and len(old_pe) == 1 and len(old_kalloc) == 1

replacements = {
    old_sleh[0]: compile_object(sleh_orig, candidate),
    old_gpu[0]: compile_object(gpu_orig, candidate),
    old_ufs[0]: compile_object(ufs_orig, candidate),
    old_vfs[0]: compile_object(vfs_orig, candidate),
    old_apfs[0]: compile_object(apfs_orig, candidate),
    old_exec[0]: compile_object(exec_orig, candidate),
    old_stubs[0]: compile_object(stubs_orig, candidate),
    old_input[0]: compile_object(input_orig, candidate),
    old_buttons[0]: compile_object(buttons_orig, candidate),
    old_pwrsrc[0]: compile_object(pwrsrc_orig, candidate),
    old_pe[0]: compile_object(pe_orig, candidate, pe_source),
}
wifi_dir = repo / "bsd/dev/lmi/wifi"
extra_objects = []
for c_name in (
    "lmi_wifi_rpmh.c",
    "umi_pcie.c",
    "umi_mhi.c",
    "lmi_wifi_smmu.c",
    "lmi_wifi_fw.c",
    "lmi_wifi_umi.c",
    "lmi_wifi_lx.c",
    "redwood_qmi.c",
    "redwood_net.c",
    "redwood_sta.c",
    "redwood_apple80211.c",
):
    extra_objects.append(compile_extra(input_orig, candidate, wifi_dir / c_name, c_name[:-2] + ".o"))

fw_asm_o = candidate / "lmi_wifi_fw_blob.o"
run(["xcrun", "clang", "-target", "arm64-apple-ios16.5", "-c", str(wifi_dir / "lmi_wifi_fw.S"), "-o", str(fw_asm_o)],
    str(wifi_dir), candidate / "lmi_wifi_fw_blob.o.log")
extra_objects.append(fw_asm_o)
extra_objects.append(compile_extra(input_orig, candidate, repo / "bsd/dev/lmi/lmi_torch.c", "lmi_torch.o"))
extra_objects.append(compile_extra(netstack_orig, candidate, repo / "iokit/Kernel/RedwoodWLAN.cpp", "RedwoodWLAN.cpo"))
extra_objects.append(Path("/Volumes/SSD/Codex-K30Pro-iOS26/work/wifi-build/out/ath11k.o"))
print("Compiled core + PM8150B Battery + PM8150L Torch + QCA6390 Wi-Fi objects", flush=True)

kernel = link(candidate, [replacements.get(path, path) for path in objects] + extra_objects)
allocator = profile / "kalloc.c"
if not allocator.exists():
    allocator = workspace / "outputs/lmi-gpu-driver-port/build/gpu-670-async/kalloc.c"
text, have, want = allocator_values(kernel, allocator)
if have != want:
    allocator = candidate / "kalloc.c"
    text = kalloc["DELTA_RE"].sub(lambda m: f"{m[1]}0x{want[0]:x}{m[3]}0x{want[1]:x}{m[5]}", text)
    text = kalloc["SIZE_RE"].sub(lambda m: f"{m[1]}0x{want[2]:x}{m[3]}0x{want[3]:x}{m[5]}", text)
    allocator.write_text(text)
    replacements[old_kalloc[0]] = compile_object(kalloc_orig, candidate, allocator)
    kernel = link(candidate, [replacements.get(path, path) for path in objects] + extra_objects)
_, have, want = allocator_values(kernel, allocator)
assert have == want
print("Candidate kalloc section constants verified:", [hex(value) for value in want], flush=True)

new_kernel = kernel.read_bytes()
pattern = rb" -v cpus=8 rootdev=ufs_darwin[^\x00]+\x00"
old_args, = re.findall(pattern, entries[0][1])
new_args, = re.findall(pattern, new_kernel)
expected_args = old_args[:-1].replace(b"fbwidth=0 fbheight=0", b"fbwidth=1125 fbheight=2436") + new_option.encode() + b"\x00"
assert new_args == expected_args
assert len(new_args) + len(b"ufs_shared_pa=0x0000000000000000") <= 608
print(f"Boot-args length: {len(new_args) + 32}/608 bytes", flush=True)

symbols = subprocess.check_output(["xcrun", "nm", "-n", candidate / "kernel.unstripped"], text=True)
for symbol in ("_pac_stats_init", "_pac_stats_report", "_pac_percpu_traps",
               "_lmi_desktop_submit", "_lmi_desktop_to_memory",
               "_lmi_wifi_init", "_lx_start", "_RedwoodWLANStart", "_redwood_apple80211_ioctl",
               "_lmi_battery_publish", "_lmi_spmi_lock", "_lmi_battery_temperature",
               "_lmi_torch_init", "_lmi_torch_publish_dt", "_annibale_torch_quiesce"):
    assert re.search(rf" {symbol}$", symbols, re.M), symbol
for executable in (entries[0][1], new_kernel):
    assert struct.unpack_from("<III", executable)[:2] == (0xfeedfacf, 0x100000c)
    for command, offset in macho_commands(executable):
        if command == 5:
            entry = struct.unpack_from("<Q", executable, offset + 272)[0]
            assert entry != 0

torch_ramdisk = Path("/Volumes/SSD/Codex-K30Pro-iOS26/work/torch-bridge/ramdisk-torch.apfs")
ramdisk_entry = (b"ramdisk", torch_ramdisk.read_bytes()) if torch_ramdisk.is_file() else entries[1]
updated_entries = [(b"kernel", new_kernel), ramdisk_entry]
payload = boot.make_xnup(updated_entries)
assert len(payload) <= 0x03fff000
kernel_part = gzip.compress(firmware + payload + bytes(-len(payload) % 16), compresslevel=9, mtime=0) + dtb
updated_parts = [kernel_part, *parts[1:]]
updated_header = header.copy()
struct.pack_into("<I", updated_header, 8, len(kernel_part))
updated_header[boot.BOOT_ID:boot.BOOT_ID + 20] = boot.boot_id(updated_parts)
packed = bytes(updated_header) + b"".join(
    part + bytes(-len(part) % len(header)) for part in updated_parts
)
pending = stage / "candidate.img"
pending.write_bytes(packed)
checked_header, checked_parts = boot.parse_image(pending.read_bytes())
assert checked_header == updated_header
assert checked_parts[1:] == parts[1:]
assert boot.split_kernel(checked_parts[0]) == (firmware, updated_entries, dtb)
assert checked_header[boot.BOOT_ID:boot.BOOT_ID + 20] == boot.boot_id(checked_parts)
result = out / "boot-lmi-ios26-gpu-670-async-pac-jit.img"
pending.replace(result)
print("Verified EFI, DTB, ramdisk, Mach-O, kalloc constants, and boot ID.")
print("Added boot arguments:", new_option.strip())
print(f"{sha256(packed).hexdigest()}  {result}  ({len(packed)} bytes)")
