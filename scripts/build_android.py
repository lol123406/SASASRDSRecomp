"""Build the Android APK (NativeActivity, no Gradle): CMake+Ninja per ABI, strip, aapt2, zipalign, apksigner.

Usage (from the repo root):
  .venv\\Scripts\\python.exe -I scripts\\build_android.py [--abi armeabi-v7a|arm64-v8a|all] [--install shield,thor,...]
                                                       [--debug] [--clean]
Output: build/android/sasr.apk. Unstripped libraries stay in build/android-<abi>/ (plus a copy named by
build-id under build/android/symbols/) for llvm-addr2line on crash addresses.

ABIs: armeabi-v7a with NDK r25c at API 19 (Shield, Android 4.4), arm64-v8a with NDK r27d at API 21
(Thor / Odin; the Odin 3 has no 32-bit userspace)."""
import argparse
import os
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
DEVICES = {'shield': '051341380375210595F2', 'thor': 'a2daa9ff', 'odin': '2cace07c', 'rgslide': 'RGSLD005312080'}
ADB = TC / 'platform-tools' / 'adb.exe'


def run(cmd, **kw):
    print('>', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def build_abi(abi, build_type, clean, defines=(), variant=''):
    ndk_name, api = ABIS[abi]
    ndk = SDK / ndk_name
    bdir = ROOT / 'build' / (f'android-{abi}-{variant}' if variant else f'android-{abi}')
    if clean and bdir.exists():
        shutil.rmtree(bdir)
    if defines or not (bdir / 'build.ninja').exists():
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


def package(abis):
    base = OUT / 'base.apk'
    run([BT / 'aapt2.exe', 'link', '-o', base, '--manifest', ROOT / 'platform' / 'android' / 'AndroidManifest.xml',
         '-I', ANDROID_JAR])
    unaligned = OUT / 'unaligned.apk'
    shutil.copy2(base, unaligned)
    with zipfile.ZipFile(unaligned, 'a', zipfile.ZIP_DEFLATED) as z:
        for abi in abis:
            z.write(OUT / 'lib' / abi / 'libsasr.so', f'lib/{abi}/libsasr.so')
    aligned = OUT / 'aligned.apk'
    run([BT / 'zipalign.exe', '-p', '-f', '4', unaligned, aligned])
    apk = OUT / 'sasr.apk'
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
    a = ap.parse_args()
    abis = list(ABIS) if a.abi == 'all' else a.abi.split(',')
    OUT.mkdir(parents=True, exist_ok=True)
    for abi in abis:
        build_abi(abi, 'RelWithDebInfo' if a.debug else 'Release', a.clean, a.define, a.variant)
    # Package every ABI that has a staged library (so a single-ABI rebuild keeps the other).
    staged = [abi for abi in ABIS if (OUT / 'lib' / abi / 'libsasr.so').exists()]
    apk = package(staged)
    for dev in filter(None, a.install.split(',')):
        run([ADB, '-s', DEVICES.get(dev, dev), 'install', '-r', apk])


if __name__ == '__main__':
    sys.exit(main())
