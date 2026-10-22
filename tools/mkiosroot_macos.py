#!/usr/bin/env python3
"""Build the iOS root filesystem image natively on macOS.

Usage:
    sudo python3 mkiosroot_macos.py IPSW_PATH OUTPUT_IMG [SIZE_GB]
"""

import os
import sys
import time
import json
import zipfile
import plistlib
import subprocess
import shutil
import tempfile

def run_cmd(cmd, check=True):
    print(f"[CMD] {' '.join(cmd)}")
    res = subprocess.run(cmd, check=False, text=True, capture_output=True)
    if res.stdout:
        print(res.stdout.strip())
    if res.stderr:
        print(res.stderr.strip())
    if check and res.returncode != 0:
        raise subprocess.CalledProcessError(res.returncode, cmd, output=res.stdout, stderr=res.stderr)
    return res

def find_dmg_in_ipsw(ipsw_path):
    print(f"[*] Reading BuildManifest from {ipsw_path}...")
    with zipfile.ZipFile(ipsw_path, 'r') as z:
        manifest_data = z.read('BuildManifest.plist')
        manifest = plistlib.loads(manifest_data)
        
        os_dmg = None
        sysos_dmg = None
        appos_dmg = None
        for identity in manifest.get('BuildIdentities', []):
            manifest_info = identity.get('Manifest', {})
            if 'OS' in manifest_info:
                os_dmg = manifest_info['OS']['Info']['Path']
            if 'Cryptex1,SystemOS' in manifest_info:
                sysos_dmg = manifest_info['Cryptex1,SystemOS']['Info']['Path']
            if 'Cryptex1,AppOS' in manifest_info:
                appos_dmg = manifest_info['Cryptex1,AppOS']['Info']['Path']
            if os_dmg and sysos_dmg and appos_dmg:
                break
        
    print(f"[*] Found DMGs: OS={os_dmg}, SystemOS={sysos_dmg}, AppOS={appos_dmg}")
    if not (os_dmg and sysos_dmg and appos_dmg):
        raise RuntimeError(f"Could not identify all required DMGs in {ipsw_path}: OS={os_dmg}, SysOS={sysos_dmg}, AppOS={appos_dmg}")
    return os_dmg, sysos_dmg, appos_dmg

def attach_dmg(dmg_path):
    res = run_cmd(['hdiutil', 'attach', '-readonly', '-nobrowse', '-plist', dmg_path])
    info = plistlib.loads(res.stdout.encode())
    mount_point = None
    whole_disk = None
    for entity in info.get('system-entities', []):
        if 'mount-point' in entity:
            mount_point = entity['mount-point']
        if 'dev-entry' in entity and not whole_disk:
            whole_disk = entity['dev-entry']
    if not mount_point:
        raise RuntimeError(f"Failed to find mount-point for {dmg_path}")
    print(f"[+] Attached {dmg_path} ({whole_disk}) at {mount_point}")
    return mount_point, whole_disk

def detach_target(mount_point, dev_entry=None):
    print(f"[-] Detaching {mount_point or dev_entry}...")
    run_cmd(['sync'], check=False)
    if mount_point and os.path.exists(mount_point):
        run_cmd(['diskutil', 'unmount', 'force', mount_point], check=False)
    if dev_entry:
        run_cmd(['diskutil', 'eject', dev_entry], check=False)
    elif mount_point:
        run_cmd(['diskutil', 'eject', mount_point], check=False)
    time.sleep(1)

def main():
    if len(sys.argv) < 3:
        print("Usage: sudo python3 mkiosroot_macos.py <IPSW_FILE> <OUTPUT_IMG> [SIZE_GB]")
        sys.exit(1)

    if os.geteuid() != 0:
        print("[!] Error: This script must be run as root (sudo) to preserve file ownership and permissions.")
        sys.exit(1)

    ipsw = os.path.abspath(sys.argv[1])
    out_img = os.path.abspath(sys.argv[2])
    size_gb = sys.argv[3] if len(sys.argv) > 3 else "12"

    work_dir = tempfile.mkdtemp(prefix="ios_root_build_")
    print(f"[*] Temporary work directory: {work_dir}")

    attached_devs = []
    target_mnt = None
    target_disk = None

    # Target raw image path (UDTO generates .cdr)
    raw_target = out_img
    if raw_target.endswith(".img") or raw_target.endswith(".raw"):
        raw_target = raw_target.rsplit(".", 1)[0]
    raw_cdr = f"{raw_target}.cdr"

    try:
        os_dmg_name, sysos_dmg_name, appos_dmg_name = find_dmg_in_ipsw(ipsw)

        # 0. Create the target Case-sensitive Journaled HFS+ image directly as UDTO raw disk
        if os.path.exists(raw_cdr):
            os.remove(raw_cdr)
        if os.path.exists(out_img):
            os.remove(out_img)

        print(f"[*] Creating {size_gb}GB Case-sensitive Journaled HFS+ raw disk directly at {raw_cdr}...")
        run_cmd([
            'hdiutil', 'create',
            '-size', f'{size_gb}g',
            '-type', 'UDTO',
            '-fs', 'Case-sensitive Journaled HFS+',
            '-volname', 'iOSRoot',
            '-layout', 'NONE',
            raw_target
        ])

        # Attach target image read-write
        res = run_cmd(['hdiutil', 'attach', raw_cdr, '-readwrite', '-plist'])
        info = plistlib.loads(res.stdout.encode())
        for entity in info.get('system-entities', []):
            if 'mount-point' in entity:
                target_mnt = entity['mount-point']
            if 'dev-entry' in entity and not target_disk:
                target_disk = entity['dev-entry']
        print(f"[+] Target mounted at {target_mnt} ({target_disk})")

        # 1. Copy OS root
        print(f"[*] Extracting {os_dmg_name} from IPSW...")
        with zipfile.ZipFile(ipsw, 'r') as z:
            z.extract(os_dmg_name, work_dir)
        os_dmg = os.path.join(work_dir, os_dmg_name)
        os_mnt, os_dev = attach_dmg(os_dmg)
        attached_devs.append((os_mnt, os_dev))

        print("[*] Copying OS root filesystem...")
        run_cmd(['rsync', '-aH', '--numeric-ids', f"{os_mnt}/", f"{target_mnt}/"])

        print("[*] Detaching and cleaning up OS DMG to save space...")
        detach_target(os_mnt, os_dev)
        attached_devs.remove((os_mnt, os_dev))
        if os.path.exists(os_dmg):
            os.remove(os_dmg)

        # 2. Copy SystemOS Cryptex
        print(f"[*] Extracting {sysos_dmg_name} from IPSW...")
        with zipfile.ZipFile(ipsw, 'r') as z:
            z.extract(sysos_dmg_name, work_dir)
        sysos_dmg = os.path.join(work_dir, sysos_dmg_name)
        sysos_mnt, sysos_dev = attach_dmg(sysos_dmg)
        attached_devs.append((sysos_mnt, sysos_dev))

        sysos_dst = os.path.join(target_mnt, "private/preboot/Cryptexes/OS")
        os.makedirs(sysos_dst, exist_ok=True)
        print("[*] Copying SystemOS cryptex...")
        run_cmd(['rsync', '-aH', '--numeric-ids', f"{sysos_mnt}/", f"{sysos_dst}/"])

        print("[*] Detaching and cleaning up SystemOS DMG to save space...")
        detach_target(sysos_mnt, sysos_dev)
        attached_devs.remove((sysos_mnt, sysos_dev))
        if os.path.exists(sysos_dmg):
            os.remove(sysos_dmg)

        # 3. Copy AppOS Cryptex
        print(f"[*] Extracting {appos_dmg_name} from IPSW...")
        with zipfile.ZipFile(ipsw, 'r') as z:
            z.extract(appos_dmg_name, work_dir)
        appos_dmg = os.path.join(work_dir, appos_dmg_name)
        appos_mnt, appos_dev = attach_dmg(appos_dmg)
        attached_devs.append((appos_mnt, appos_dev))

        appos_dst = os.path.join(target_mnt, "private/preboot/Cryptexes/App")
        os.makedirs(appos_dst, exist_ok=True)
        print("[*] Copying AppOS cryptex...")
        run_cmd(['rsync', '-aH', '--numeric-ids', f"{appos_mnt}/", f"{appos_dst}/"])

        print("[*] Detaching and cleaning up AppOS DMG to save space...")
        detach_target(appos_mnt, appos_dev)
        attached_devs.remove((appos_mnt, appos_dev))
        if os.path.exists(appos_dmg):
            os.remove(appos_dmg)

        # 4. Link Shared Cache
        dsc = "private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld"
        dsc_src = os.path.join(target_mnt, dsc)
        dsc_dst = os.path.join(target_mnt, "System/Library/Caches/com.apple.dyld")
        os.makedirs(dsc_dst, exist_ok=True)
        print("[*] Hard-linking dyld shared cache...")
        if os.path.exists(dsc_src):
            for f in os.listdir(dsc_src):
                src_file = os.path.join(dsc_src, f)
                dst_file = os.path.join(dsc_dst, f)
                if not os.path.exists(dst_file):
                    os.link(src_file, dst_file)

        # 5. Link Cryptex binaries & libraries
        print("[*] Hard-linking cryptex files into root...")
        for c in ["OS", "App"]:
            base_c = os.path.join(target_mnt, "private/preboot/Cryptexes", c)
            for root, _, files in os.walk(base_c):
                if 'System/Library/Caches/com.apple.dyld' in root:
                    continue
                rel_dir = os.path.relpath(root, base_c)
                for f in files:
                    src_f = os.path.join(root, f)
                    target_f = os.path.join(target_mnt, rel_dir, f) if rel_dir != "." else os.path.join(target_mnt, f)
                    if not os.path.exists(target_f) and not os.path.islink(target_f):
                        os.makedirs(os.path.dirname(target_f), exist_ok=True)
                        if os.path.islink(src_f):
                            link_target = os.readlink(src_f)
                            os.symlink(link_target, target_f)
                        else:
                            os.link(src_f, target_f)

        # 6. Set up logd log stores
        print("[*] Setting up logd stores...")
        db_dir = os.path.join(target_mnt, "private/var/db")
        diag_dir = os.path.join(db_dir, "diagnostics")
        uuid_dir = os.path.join(db_dir, "uuidtext")
        timesync_dir = os.path.join(diag_dir, "timesync")
        os.makedirs(diag_dir, exist_ok=True)
        os.chown(diag_dir, 272, 272)
        os.chmod(diag_dir, 0o751)

        for d in [uuid_dir, timesync_dir]:
            os.makedirs(d, exist_ok=True)
            os.chown(d, 272, 272)
            os.chmod(d, 0o755)

        for d in [diag_dir, uuid_dir, timesync_dir]:
            migrated = os.path.join(d, ".migrated")
            with open(migrated, "wb") as f:
                pass
            os.chown(migrated, 272, 272)
            os.chmod(migrated, 0o644)

        # 7. System keybag
        print("[*] Writing system keybag...")
        kb_dir = os.path.join(target_mnt, "private/var/keybags")
        os.makedirs(kb_dir, exist_ok=True)
        os.chown(kb_dir, 0, 0)
        os.chmod(kb_dir, 0o700)
        kb_file = os.path.join(kb_dir, "systembag.kb")
        kb_content = b'<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>\n'
        with open(kb_file, "wb") as f:
            f.write(kb_content)
        os.chown(kb_file, 0, 0)
        os.chmod(kb_file, 0o600)

        # 8. Apply SWEET root tweaks
        print("[*] Applying sweet-root-tweaks.py...")
        script_dir = os.path.dirname(os.path.abspath(__file__))
        tweaks_script = os.path.join(script_dir, "sweet-root-tweaks.py")
        run_cmd([sys.executable, tweaks_script, target_mnt])

        print("[*] Unmounting target volume...")
        detach_target(target_mnt, target_disk)
        target_mnt = None
        target_disk = None

        if os.path.exists(raw_cdr):
            if out_img != raw_cdr:
                os.rename(raw_cdr, out_img)

        print(f"\n[SUCCESS] iOS rootfs generated successfully at: {out_img}")
        print(f"[*] Final size: {os.path.getsize(out_img) / (1024**3):.2f} GB")

    finally:
        if target_mnt or target_disk:
            detach_target(target_mnt, target_disk)
        for m, d in attached_devs:
            detach_target(m, d)
        shutil.rmtree(work_dir, ignore_errors=True)

if __name__ == '__main__':
    main()
