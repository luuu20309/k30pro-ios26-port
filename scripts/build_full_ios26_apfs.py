#!/usr/bin/env python3
"""Build a full iOS 26 APFS system root (all apps, wallpapers, Simplified Chinese + EN, no Setup.app)."""
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import importlib.util
import os
from pathlib import Path
import stat
import sys
import time

BUILDER_PATH = Path("/Volumes/SSD/Users/luuu/Documents/Codex/2026-12-09/ban/work/xnu-build/diagnostic/recovery-untimed/mkapfs-metal.py")
OS_MOUNT = Path("/Volumes/SSD/Users/luuu/Documents/Codex/2026-12-09/ban/work/xnu-build/ios26-mounts/os")
SYS_MOUNT = Path("/Volumes/SSD/Users/luuu/Documents/Codex/2026-12-09/ban/work/xnu-build/ios26-mounts/systemos")
APP_MOUNT = Path("/Volumes/SSD/Users/luuu/Documents/Codex/2026-12-09/ban/work/xnu-build/ios26-mounts/appos")
OUTPUT = Path("/Volumes/SSD/Codex-K30Pro-iOS26/work/ios26-full-zh-no-setup.apfs")
SPOOL = Path("/Volumes/SSD/Codex-K30Pro-iOS26/work/ios26-full-zh-no-setup.spool")

# Hard limit: darwin_var starts at UFS block 4,194,308 (4 KB blocks = 17,179,885,568 bytes).
MAX_DARWIN_SYSTEM_BYTES = 4194304 * 4096  # 16 GiB = 17,179,869,184 bytes

DYLD_CACHE = ["System", "Library", "Caches", "com.apple.dyld"]
KEEP_LANG = {
    "Base", "en", "en_US", "en_GB", "English",
    "zh", "zh_CN", "zh-Hans", "zh_Hans", "zh-Hans_CN", "zh_Hans_CN",
}


def load_builder(path: Path):
    spec = importlib.util.spec_from_file_location("mkapfs_metal", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class BoundedCompression:
    def __init__(self):
        self.pool = ThreadPoolExecutor(max_workers=8)

    def map(self, function, paths, chunksize):
        pending = deque()
        for path in paths:
            pending.append(self.pool.submit(function, path))
            if len(pending) == 16:
                yield pending.popleft().result()
        while pending:
            yield pending.popleft().result()

    def shutdown(self):
        self.pool.shutdown()


def directory(builder, node, names):
    for name in names:
        child = node.children.get(name)
        if child is None:
            child = builder.Node(name, stat.S_IFDIR | 0o755)
            node.children[name] = child
        if not stat.S_ISDIR(child.mode):
            raise ValueError(f"expected directory at {name}")
        node = child
    return node


SECRET_FALLBACK = {
    "master.passwd": Path("/tmp/os-secrets/master.passwd"),
    "psk.txt": Path("/tmp/os-secrets/psk.txt"),
    "anonymous.conf": Path("/tmp/os-secrets/anonymous.conf"),
}

def read_node(builder, path: Path, name: str, skip=(), omit_symbols=False, excluded=frozenset(), filter_lang=False):
    info = path.lstat()
    if stat.S_ISDIR(info.st_mode):
        node = builder.Node(name, info.st_mode)
        try:
            entries = sorted(path.iterdir())
        except PermissionError:
            entries = []
        for entry in entries:
            if entry in excluded or entry.name in skip:
                continue
            if omit_symbols and entry.name.startswith("dyld_shared_cache_") and entry.name.endswith(".symbols"):
                continue
            if filter_lang and entry.name.endswith(".lproj") and entry.name[:-6] not in KEEP_LANG:
                continue
            child = read_node(
                builder, entry, entry.name,
                omit_symbols=omit_symbols, excluded=excluded, filter_lang=filter_lang,
            )
            if child is not None:
                node.children[entry.name] = child
    elif stat.S_ISREG(info.st_mode):
        src = path
        if not os.access(path, os.R_OK):
            fb = SECRET_FALLBACK.get(name)
            if fb is not None and fb.is_file():
                src = fb
            else:
                return None
        node = builder.Node(name, info.st_mode, source=src)
        node.source_size = info.st_size
    elif stat.S_ISLNK(info.st_mode):
        node = builder.Node(name, info.st_mode, target=os.fsencode(os.readlink(path)))
    else:
        return None
    node.uid, node.gid = info.st_uid, info.st_gid
    return node


def main():
    t0 = time.monotonic()
    builder = load_builder(BUILDER_PATH)

    stock_launchd = OS_MOUNT / "sbin/launchd"
    stock_cache = SYS_MOUNT.joinpath(*DYLD_CACHE, "dyld_shared_cache_arm64e")
    for path in (stock_launchd, stock_cache):
        if not path.is_file() or path.stat().st_uid != 0:
            raise SystemExit(f"Mount check failed for {path} (missing or uid != 0)")

    # Omit Setup.app so boot skips Setup Assistant and goes straight to desktop.
    # Also exclude private/var/staged_system_apps and private/var/MobileAsset from
    # /private/var (where darwin_var mount would hide them) and place them in
    # /Applications and /System/Library/LmiMobileAsset instead.
    excluded = {
        OS_MOUNT / "Applications/Setup.app",
        OS_MOUNT / "private/var/staged_system_apps",
        OS_MOUNT / "private/var/MobileAsset",
    }

    print("Scanning OS volume (all apps, wallpapers, EN + zh-Hans)...", flush=True)
    root = read_node(
        builder, OS_MOUNT, "",
        skip={".b", ".file", ".fseventsd", ".Spotlight-V100", ".Trashes"},
        excluded=excluded,
        filter_lang=True,
    )
    # Merge all staged_system_apps/*.app directly into /Applications so SpringBoard
    # and lsd see them even when darwin_var is mounted onto /private/var.
    staged_dir = OS_MOUNT / "private/var/staged_system_apps"
    apps_node = root.children["Applications"]
    merged_apps = 0
    if staged_dir.is_dir():
        for entry in sorted(staged_dir.iterdir()):
            if entry.name.endswith(".app") and entry.name not in apps_node.children:
                child = read_node(builder, entry, entry.name, filter_lang=True)
                if child is not None:
                    apps_node.children[entry.name] = child
                    merged_apps += 1
    print(f"Merged {merged_apps} staged_system_apps into /Applications (total={len(apps_node.children)})", flush=True)

    # Preserve MobileAsset under /System/Library/LmiMobileAsset (symlinked from /private/var/MobileAsset)
    ma_dir = OS_MOUNT / "private/var/MobileAsset"
    if ma_dir.is_dir():
        sys_lib = directory(builder, root, ["System", "Library"])
        sys_lib.children["LmiMobileAsset"] = read_node(builder, ma_dir, "LmiMobileAsset", filter_lang=True)
        print("Staged /System/Library/LmiMobileAsset for wallpapers & assets", flush=True)
    print(f"OS scan done in {time.monotonic() - t0:.1f}s. Scanning SystemOS...", flush=True)
    system = directory(builder, root, ["System", "Cryptexes"])
    system.children["OS"] = read_node(builder, SYS_MOUNT, "OS", omit_symbols=True)
    if APP_MOUNT.is_dir():
        system.children["App"] = read_node(builder, APP_MOUNT, "App")

    # Move dyld shared cache to root volume for ignition_level=1, symlink from Cryptexes/OS
    cache_name = DYLD_CACHE[-1]
    cryptex = directory(builder, system.children["OS"], DYLD_CACHE[:-1])
    system_cache = directory(builder, root, DYLD_CACHE[:-1])
    if cache_name in system_cache.children:
        raise ValueError("root volume already contains a dyld cache directory")
    system_cache.children[cache_name] = cryptex.children.pop(cache_name)
    cryptex.children[cache_name] = builder.Node(
        cache_name, stat.S_IFLNK | 0o777, target=os.fsencode("/" + "/".join(DYLD_CACHE)),
    )
    directory(builder, root, ["dev"])
    assert "master.passwd" in root.children["private"].children["etc"].children, "master.passwd missing!"
    mp = root.children["private"].children["etc"].children["master.passwd"]
    print(f"Verified /private/etc/master.passwd: size={mp.source_size}, uid={mp.uid}, gid={mp.gid}, mode={oct(mp.mode)}", flush=True)

    def bytes_of(node):
        if node.source:
            return node.source_size
        return sum(bytes_of(c) for c in node.children.values())

    logical = bytes_of(root)
    print(f"Logical size before compression: {logical:,} bytes ({logical / 1e9:.2f} GB)", flush=True)

    if SPOOL.exists():
        SPOOL.unlink()
    builder.concurrent.futures.ProcessPoolExecutor = BoundedCompression
    print("Compressing and laying out APFS container (this takes a few minutes)...", flush=True)
    with SPOOL.open("x+b") as spool:
        try:
            volume = builder.Volume(0, "K30System", root, True, time.time_ns(), spool)
            container = builder.Container([volume], 256, OUTPUT.name)
            container.layout()
            size = container.block_count * builder.BS
            print(
                f"APFS compressed size: {size:,} bytes ({size / (1024**3):.2f} GiB); "
                f"darwin system limit: {MAX_DARWIN_SYSTEM_BYTES:,} bytes (16.00 GiB)",
                flush=True,
            )
            if size > MAX_DARWIN_SYSTEM_BYTES:
                raise ValueError(f"APFS image ({size}) exceeds 16 GiB darwin system window!")
            partial = OUTPUT.with_suffix(".partial")
            if partial.exists():
                partial.unlink()
            print(f"Writing {partial}...", flush=True)
            container.write(partial)
            partial.replace(OUTPUT)
            print(f"DONE in {time.monotonic() - t0:.1f}s -> {OUTPUT} ({size:,} bytes)", flush=True)
        finally:
            if SPOOL.exists():
                SPOOL.unlink()


if __name__ == "__main__":
    main()
