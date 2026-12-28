"""Build the Android APK (NativeActivity, no Gradle): CMake+Ninja per ABI, strip, aapt2, zipalign, apksigner.

Usage (from the repo root):
  .venv\\Scripts\\python.exe -I scripts\\build_android.py [--abi armeabi-v7a|arm64-v8a|all] [--install shield,thor,...]
                                                       [--debug] [--clean] [--beta]
Output: build/android/sasr.apk.
--beta: Release build (re-configured) of both ABIs in one universal APK, copied to
build/android/release/sasr-<versionName>-universal.apk with sasr-<versionName>-symbols.zip (the unstripped
libraries, for scripts/crash_symbolize.py on the crash reports the app writes to games/sasr/logs/).
The version comes from platform/android/AndroidManifest.xml (bump versionName + versionCode per beta).
Launcher icon: Game/icon.png, scaled to the mipmap densities. Unstripped libraries stay in build/android-<abi>/ (plus a copy named by
build-id under build/android/symbols/) for llvm-addr2line on crash addresses.

ABIs: armeabi-v7a with NDK r25c at API 19 (Shield, Android 4.4), arm64-v8a with NDK r27d at API 21
(Thor / Odin; the Odin 3 has no 32-bit userspace)."""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TC = ROOT / 'toolchains'
SDK = TC / 'android-sdk'
BT = SDK / 'build-tools' / '35.0.0'
ANDROID_JAR = next((SDK / 'platforms').glob('*/android.jar'))
JAVA = TC / 'java' / 'jdk17.0.21.1-win_x64' / 'bin' / 'java.exe'
KEYTOOL = JAVA.parent / 'keytool.exe'
NINJA = TC / 'ninja' / 'ninja.exe'
OUT = ROOT / 'build' / 'android'
ABIS = {
    'armeabi-v7a': ('android-ndk-r25c', 19),
    'arm64-v8a': ('android-ndk-r27d', 21),
}
DEVICES = {'shield': '051341380375210595F2', 'thor': 'a2daa9ff', 'odin': '2cace07c', 'rgslide': 'RGSLD005312080',
           # compatibility devices (2026-12-26): Nexus 4 + G3 are 32-bit only (armeabi-v7a)
           'nexus4': '050692b0961acc02', 's6': '1215fcdc6b641704', 'g3': 'LGD8529d176e48', 'v20': 'LGH873b612e462'}
ADB = TC / 'platform-tools' / 'adb.exe'


def run(cmd, **kw):
    print('>', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def build_abi(abi, build_type, clean, defines=(), variant='', configure=False):
    ndk_name, api = ABIS[abi]
    ndk = SDK / ndk_name
    bdir = ROOT / 'build' / (f'android-{abi}-{variant}' if variant else f'android-{abi}')
    if clean and bdir.exists():
        shutil.rmtree(bdir)
    if defines or configure or not (bdir / 'build.ninja').exists():
        run(['cmake', '-S', ROOT, '-B', bdir, '-G', 'Ninja', f'-DCMAKE_MAKE_PROGRAM={NINJA.as_posix()}',
             f'-DCMAKE_TOOLCHAIN_FILE={(ndk / "build" / "cmake" / "android.toolchain.cmake").as_posix()}',
             f'-DANDROID_ABI={abi}', f'-DANDROID_PLATFORM=android-{api}', f'-DCMAKE_BUILD_TYPE={build_type}',
             '-DANDROID_ARM_NEON=ON'] + [f'-D{d}' for d in defines])
    run(['cmake', '--build', bdir, '--target', 'sasr'])
    lib = bdir / 'libsasr.so'
    strip = next((ndk / 'toolchains' / 'llvm' / 'prebuilt').glob('*/bin/llvm-strip.exe'))
    stage = OUT / 'lib' / abi
    stage.mkdir(parents=True, exist_ok=True)
    run([strip, '--strip-unneeded', '-o', stage / 'libsasr.so', lib])
    # Keep the unstripped library by build-id for symbolizing crashes.
    readelf = strip.parent / 'llvm-readelf.exe'
    notes = subprocess.run([str(readelf), '-n', str(lib)], capture_output=True, text=True).stdout
    bid = next((l.split(':')[-1].strip() for l in notes.splitlines() if 'Build ID' in l), 'unknown')
    sym = OUT / 'symbols' / abi
    sym.mkdir(parents=True, exist_ok=True)
    shutil.copy2(lib, sym / f'libsasr-{bid}.so')
    print(f'{abi}: {lib.stat().st_size // 1024} KB unstripped, {(stage / "libsasr.so").stat().st_size // 1024} KB stripped, build-id {bid}')


def keystore():
    ks = OUT / 'debug.keystore'
    if not ks.exists():
        run([KEYTOOL, '-genkeypair', '-keystore', ks, '-alias', 'androiddebugkey', '-keyalg', 'RSA', '-keysize', '2048',
             '-validity', '10000', '-dname', 'CN=Android Debug,O=Android,C=US', '-storepass', 'android', '-keypass', 'android'])
    return ks


PORT_DATA = ROOT / 'build' / 'portdata'


def build_port_data():
    """The port's built-in game-file changes (menus), scripts/ui/build_fe.py -> build/portdata."""
    if PORT_DATA.exists():
        shutil.rmtree(PORT_DATA)
    run([sys.executable, '-I', ROOT / 'scripts' / 'ui' / 'build_fe.py', '--out', PORT_DATA])


def add_port_data(z):
    """assets/port/<path> + assets/port/index.txt ("stamp <sha1 of names+contents>", then the
    paths); android_main.c unpacks them once per stamp and applies them before <files>/mods."""
    files = sorted(p for p in PORT_DATA.rglob('*') if p.is_file())
    h = hashlib.sha1()
    rels = []
    for p in files:
        rel = p.relative_to(PORT_DATA).as_posix()
        data = p.read_bytes()
        h.update(rel.encode() + b'\0' + data)
        z.writestr(f'assets/port/{rel}', data)
        rels.append(rel)
    z.writestr('assets/port/index.txt', 'stamp %s\n%s\n' % (h.hexdigest()[:16], '\n'.join(rels)))
    print(f'port data: {len(rels)} files, stamp {h.hexdigest()[:16]}')


ICON = ROOT / 'Game' / 'icon.png'
MANIFEST = ROOT / 'platform' / 'android' / 'AndroidManifest.xml'


def manifest_version():
    text = MANIFEST.read_text(encoding='utf-8')
    return (re.search(r'android:versionName="([^"]+)"', text).group(1),
            int(re.search(r'android:versionCode="(\d+)"', text).group(1)))


def icon_resources():
    """Game/icon.png -> res/mipmap-<density>/ic_launcher.png (48 dp), compiled by aapt2 -> res.zip."""
    from PIL import Image
    if not ICON.exists():
        sys.exit(f'missing launcher icon {ICON}')
    res = OUT / 'res'
    if res.exists():
        shutil.rmtree(res)
    src = Image.open(ICON).convert('RGBA')
    for density, px in (('mdpi', 48), ('hdpi', 72), ('xhdpi', 96), ('xxhdpi', 144), ('xxxhdpi', 192)):
        d = res / f'mipmap-{density}'
        d.mkdir(parents=True)
        src.resize((px, px), Image.LANCZOS).save(d / 'ic_launcher.png', optimize=True)
    flat = OUT / 'res.zip'
    run([BT / 'aapt2.exe', 'compile', '--dir', res, '-o', flat])
    return flat


def package(abis, apk_name='sasr.apk'):
    base = OUT / 'base.apk'
    run([BT / 'aapt2.exe', 'link', '-o', base, '--manifest', MANIFEST, '-I', ANDROID_JAR, icon_resources()])
    unaligned = OUT / 'unaligned.apk'
    shutil.copy2(base, unaligned)
    with zipfile.ZipFile(unaligned, 'a', zipfile.ZIP_DEFLATED) as z:
        for abi in abis:
            z.write(OUT / 'lib' / abi / 'libsasr.so', f'lib/{abi}/libsasr.so')
        add_port_data(z)
        for p in sorted((ROOT / 'data' / 'lights').glob('*.txt')):    # scene lighting, sasr/scene_light.h
            z.write(p, f'assets/lights/{p.name}')
    aligned = OUT / 'aligned.apk'
    run([BT / 'zipalign.exe', '-p', '-f', '4', unaligned, aligned])
    apk = OUT / apk_name
    run([JAVA, '-jar', BT / 'lib' / 'apksigner.jar', 'sign', '--ks', keystore(), '--ks-pass', 'pass:android',
         '--min-sdk-version', '19', '--out', apk, aligned])
    print(f'APK: {apk} ({apk.stat().st_size // 1024} KB)')
    return apk


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--abi', default='all')
    ap.add_argument('--install', default='')
    ap.add_argument('--debug', action='store_true')
    ap.add_argument('--clean', action='store_true')
    ap.add_argument('--define', action='append', default=[], help='extra CMake definition, e.g. SASR_TRACE=ON (debug builds)')
    ap.add_argument('--variant', default='', help='separate build directory suffix for --define builds')
    ap.add_argument('--beta', action='store_true', help='Release universal APK + symbols zip in build/android/release')
    a = ap.parse_args()
    if a.beta and (a.debug or a.define or a.variant or a.abi != 'all'):
        sys.exit('--beta is a plain Release build of every ABI (no --debug/--define/--variant/--abi)')
    abis = list(ABIS) if a.abi == 'all' else a.abi.split(',')
    OUT.mkdir(parents=True, exist_ok=True)
    for abi in abis:
        build_abi(abi, 'RelWithDebInfo' if a.debug else 'Release', a.clean, a.define, a.variant, configure=a.beta)
    # Package every ABI that has a staged library (so a single-ABI rebuild keeps the other).
    staged = [abi for abi in ABIS if (OUT / 'lib' / abi / 'libsasr.so').exists()]
    build_port_data()
    apk = package(staged)
    if a.beta:
        apk = release(staged)
    for dev in filter(None, a.install.split(',')):
        serial = DEVICES.get(dev, dev)
        # -g grants the storage permission up front (API 23+; Android 4.4's pm has no -g).
        sdk = subprocess.run([str(ADB), '-s', serial, 'shell', 'getprop', 'ro.build.version.sdk'],
                             capture_output=True, text=True).stdout.strip()
        run([ADB, '-s', serial, 'install', '-r'] + (['-g'] if sdk.isdigit() and int(sdk) >= 23 else []) + [apk])


def release(staged):
    """build/android/release/sasr-<version>-universal.apk + the matching symbols zip."""
    if sorted(staged) != sorted(ABIS):
        sys.exit(f'beta needs every ABI, have {staged}')
    name, code = manifest_version()
    rel = OUT / 'release'
    rel.mkdir(exist_ok=True)
    apk = rel / f'sasr-{name}-universal.apk'
    shutil.copy2(OUT / 'sasr.apk', apk)
    with zipfile.ZipFile(apk) as z:
        libs = sorted(n for n in z.namelist() if n.startswith('lib/'))
    sym = rel / f'sasr-{name}-symbols.zip'
    with zipfile.ZipFile(sym, 'w', zipfile.ZIP_DEFLATED) as z:
        for abi in staged:
            unstripped = ROOT / 'build' / f'android-{abi}' / 'libsasr.so'
            z.write(unstripped, f'{abi}/libsasr.so')
    print(f'BETA {name} (versionCode {code}): {apk} ({apk.stat().st_size // 1024} KB), libs {libs}')
    print(f'symbols: {sym}')
    return apk


if __name__ == '__main__':
    sys.exit(main())
