"""End-to-end test for sv_novsync.dll.

1. Rebuilds the mod from sv_novsync.c.
2. Ports the mod's signature scans to Python and runs them over the real NABLA
   soundvoltex.dll files. Each must yield exactly one site:
   - the vsync branch, bytes `74 07` - RVA 0x5A0E8B on KFC-2026071400,
     0x59A1EB on KFC-2026080500, 0x5B20BB on KFC-2026102700;
   - the two extra "Valkyrie Mode 60Hz" branches (patcher.573.moe): boot site
     0x3F7ED8 and frametime site 0x5B29E0 on KFC-2026102700.
3. Builds a stand-in soundvoltex.dll carrying the vsync signature (log string +
   branch + lea) that then creates a real D3D9Ex device and presents frames
   through swapchain 0's Present - the same path the game uses. Asserts the
   `74 07` becomes `EB 1F`, the log records `patched rva`, and the mod's
   frame cap holds the present rate at ~60 fps (the stand-in would run at
   hundreds of fps without the cap).

Run:  python test.py
"""
import ctypes
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
NEEDLE = b"Using D3DPRESENT_INTERVAL_IMMEDIATE"
NEEDLE_KBT = b"kbt.dll\x00"
# (path, vsync rva, valkyrie boot rva or None, valkyrie frametime rva or None)
REAL_DLLS = [
    (r"D:\Ladder\KFC-2026071400 (1)\SOUND VOLTEX NABLA\modules\soundvoltex.dll",
     0x5A0E8B, None, None),
    (r"D:\kfc\KFC-2026071400 to 2026080500\contents\modules\soundvoltex.dll",
     0x59A1EB, None, None),
    (r"C:\Users\ooz\Downloads\soundvoltex.dll",
     0x5B20BB, 0x3F7ED8, 0x5B29E0),
    (r"D:\SOUND VOLTEX NABLA\modules\soundvoltex.dll",
     0x5B20BB, 0x3F7ED8, 0x5B29E0),
]
WANT_BEFORE = b"\x74\x07"
WANT_AFTER = b"\xeb\x1f"

# Stand-in blob: the branch at 0x00 whose jne target (0x21) holds, at 0x35, a
# lea rax,[rip+0x44] pointing at the log string at 0x80. disp32 is a constant
# because lea and string live in the same array.
BLOB_LEN = 0x100
BLOB = bytearray(BLOB_LEN)
BLOB[0x00:0x09] = b"\x74\x07\x83\x7c\x24\x54\x78\x75\x18"
BLOB[0x35:0x3C] = b"\x48\x8d\x05\x44\x00\x00\x00"
BLOB[0x80:0x80 + len(NEEDLE)] = NEEDLE
NEEDLE_HEAD = bytes(BLOB[0x00:0x09])

# Stand-in source: the signature blob above plus a render loop that mirrors
# the game - Direct3DCreate9Ex through the IAT, CreateDeviceEx through the
# vtable, then Present through swapchain 0. The loop waits for `go` (set by
# the test once the mod's hooks are installed) and counts presents in
# `presents`; without the mod's cap that counter runs at hundreds per second.
FAKE_SRC = r'''
#include <windows.h>
#include <d3d9.h>

__declspec(dllexport) unsigned char blob[0x100] = { %s };
__declspec(dllexport) volatile long long presents = 0;
__declspec(dllexport) volatile long go = 0;
__declspec(dllexport) volatile long stop = 0;
__declspec(dllexport) int dummy(void) { return 0; }

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI render(void *arg)
{
    WNDCLASSW wc;
    HWND hwnd;
    IDirect3D9Ex *d3d = NULL;
    IDirect3DDevice9Ex *dev = NULL;
    IDirect3DSwapChain9 *sc = NULL;
    D3DPRESENT_PARAMETERS pp;
    HRESULT hr;
    (void)arg;

    while (!go) Sleep(10); /* wait until sv_novsync has installed its hooks */

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"sv_novsync_test";
    RegisterClassW(&wc);
    hwnd = CreateWindowExW(0, L"sv_novsync_test", L"", WS_OVERLAPPED,
                           0, 0, 64, 64, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return 1;
    if (Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d) != S_OK) return 2;

    memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    hr = d3d->lpVtbl->CreateDeviceEx(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                     hwnd, D3DCREATE_HARDWARE_VERTEXPROCESSING,
                                     &pp, NULL, &dev);
    if (FAILED(hr))
        hr = d3d->lpVtbl->CreateDeviceEx(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                         hwnd,
                                         D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                         &pp, NULL, &dev);
    if (FAILED(hr)) return 3;
    if (FAILED(dev->lpVtbl->GetSwapChain(dev, 0, &sc)) || !sc) return 4;

    while (!stop) {
        sc->lpVtbl->Present(sc, NULL, NULL, NULL, NULL, 0);
        presents++;
        Sleep(0);
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *p)
{
    (void)h; (void)p;
    if (reason == DLL_PROCESS_ATTACH)
        CloseHandle(CreateThread(NULL, 0, render, NULL, 0, NULL));
    return TRUE;
}
'''


def export_rva(path, name):
    pe = pefile.PE(path)
    for s in pe.DIRECTORY_ENTRY_EXPORT.symbols:
        if s.name == name.encode():
            return s.address
    raise KeyError(name)


def which(exe):
    for d in os.environ.get("PATH", "").split(os.pathsep):
        p = os.path.join(d, exe + ".exe")
        if os.path.isfile(p):
            return p
    return None


def find_zig():
    hit = os.environ.get("ZIG") or which("zig")
    if hit:
        return hit
    hits = glob.glob(os.path.join(
        os.environ["LOCALAPPDATA"], "Microsoft", "WinGet", "Packages",
        "zig.zig_*", "*", "zig.exe"))
    if not hits:
        sys.exit("zig not found; run: winget install --id zig.zig")
    return hits[0]


def build(zig, out, src, *extra):
    cmd = [zig, "cc", "-target", "x86_64-windows-gnu", "-shared", "-Os",
           "-o", out, src, *extra]
    print("+", " ".join(cmd))
    subprocess.run(cmd, check=True)


def find_site(path):
    """Port of find_site() in sv_novsync.c. Returns (status, rva)."""
    pe = pefile.PE(path, fast_load=True)
    data = open(path, "rb").read()
    secs = [(s.VirtualAddress,
             data[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData])
            for s in pe.sections]

    str_rva = None
    for va, raw in secs:
        i = raw.find(NEEDLE)
        if i >= 0:
            str_rva = va + i
            break
    if str_rva is None:
        return "no-string", None

    site, hits = None, 0
    for va, raw in secs:
        for j in range(len(raw) - 8):
            if (raw[j] != 0x74 or raw[j + 2] != 0x83 or raw[j + 3] != 0x7C
                    or raw[j + 4] != 0x24 or raw[j + 7] != 0x75):
                continue
            t = j + 9 + struct.unpack("b", raw[j + 8:j + 9])[0]
            if t < 0 or t + 0x40 > len(raw):
                continue
            for k in range(0x40 - 6):
                q = t + k
                if not (0x48 <= raw[q] <= 0x4F and raw[q + 1] == 0x8D
                        and (raw[q + 2] & 0xC7) == 0x05):
                    continue
                disp = struct.unpack("<i", raw[q + 3:q + 7])[0]
                if va + q + 7 + disp == str_rva:
                    hits += 1
                    site = va + j
                    break
            if hits > 1:
                return "multi", None
    if site is None:
        return "no-site", None
    return "ok", site


def find_valk_boot(path):
    """Port of find_valk_boot(): `test al,al / je / call` lea-anchored on the
    first "kbt.dll" reference. Returns (status, rva of the 74 byte)."""
    pe = pefile.PE(path, fast_load=True)
    data = open(path, "rb").read()
    secs = [(s.VirtualAddress,
             data[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData])
            for s in pe.sections]

    kbt = None
    for va, raw in secs:
        i = raw.find(NEEDLE_KBT)
        if i >= 0:
            kbt = va + i
            break
    if kbt is None:
        return "no-string", None

    site, hits = None, 0
    for va, raw in secs:
        for j in range(len(raw) - 16):
            if (raw[j:j + 3] != b"\x84\xc0\x74" or raw[j + 4] != 0xE8
                    or raw[j + 9:j + 12] != b"\x48\x8d\x0d"):
                continue
            disp = struct.unpack("<i", raw[j + 12:j + 16])[0]
            if va + j + 16 + disp != kbt:
                continue
            hits += 1
            site = va + j + 2
            if hits > 1:
                return "multi", None
    if site is None:
        return "no-site", None
    return "ok", site


def find_valk_frame(path):
    """Port of find_valk_frame(): `mov edi,60000 / test al,al / je / call /
    mov ebx,120000`. Returns (status, rva of the 74 byte)."""
    pe = pefile.PE(path, fast_load=True)
    data = open(path, "rb").read()
    secs = [(s.VirtualAddress,
             data[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData])
            for s in pe.sections]

    pat = re.compile(rb"\xbf\x60\xea\x00\x00\x84\xc0\x74.\xe8...."
                     rb"\xbb\xc0\xd4\x01\x00", re.S)
    site, hits = None, 0
    for va, raw in secs:
        for m in pat.finditer(raw):
            hits += 1
            site = va + m.start() + 7
            if hits > 1:
                return "multi", None
    if site is None:
        return "no-site", None
    return "ok", site


def load_and_wait(mod_dll, target, expect):
    handle = ctypes.WinDLL(mod_dll)
    for _ in range(100):
        if bytes(target) == expect:
            return handle
        time.sleep(0.02)
    raise AssertionError("got %s, want %s" % (bytes(target).hex(), expect.hex()))


def check_real(zig, mod_dll):
    del zig, mod_dll
    for path, want, want_boot, want_frame in REAL_DLLS:
        if not os.path.isfile(path):
            print("SKIP: not present:", path)
            continue
        st, rva = find_site(path)
        assert st == "ok" and rva == want, "%s -> %s 0x%x" % (path, st, rva or 0)
        got = pefile.PE(path, fast_load=True).get_data(rva, 2)
        assert got == WANT_BEFORE, "bytes at 0x%x: %s" % (rva, got.hex())
        print("OK: scan finds one site at rva 0x%x (%s)"
              % (rva, os.path.basename(os.path.dirname(path))))

        for name, fn, want_rva in (("boot", find_valk_boot, want_boot),
                                   ("frametime", find_valk_frame, want_frame)):
            st, vrva = fn(path)
            if want_rva is None:
                # build not verified against the patcher json; only warn
                print("  valkyrie %s: %s (rva %s)"
                      % (name, st, hex(vrva) if vrva else "-"))
                continue
            assert st == "ok" and vrva == want_rva, \
                "%s valkyrie %s -> %s 0x%x (want 0x%x)" \
                % (path, name, st, vrva or 0, want_rva)
            byte = pefile.PE(path, fast_load=True).get_data(vrva, 1)
            assert byte == b"\x74", "valkyrie %s byte: %s" % (name, byte.hex())
            print("OK: valkyrie %s site at rva 0x%x" % (name, vrva))


def main():
    zig = find_zig()
    mod_dll = os.path.join(HERE, "sv_novsync.dll")
    build(zig, mod_dll, os.path.join(HERE, "sv_novsync.c"))

    check_real(zig, mod_dll)

    tmp = tempfile.mkdtemp(prefix="sv_novsync_")
    log = os.path.join(HERE, "sv_novsync.log")
    try:
        fake_dll = os.path.join(tmp, "soundvoltex.dll")
        fake_c = os.path.join(tmp, "fake.c")
        with open(fake_c, "w") as f:
            f.write(FAKE_SRC % ", ".join("0x%02X" % b for b in
                                        BLOB[:0x80 + len(NEEDLE)]))
        build(zig, fake_dll, fake_c, "-ld3d9")

        pe = pefile.PE(fake_dll, fast_load=True)
        data = open(fake_dll, "rb").read()
        fake_rva = None
        for s in pe.sections:
            i = data[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData] \
                .find(NEEDLE_HEAD)
            if i >= 0:
                fake_rva = s.VirtualAddress + i
                break
        assert fake_rva is not None, "stand-in patch site not found"
        assert pe.get_data(fake_rva, 2) == WANT_BEFORE

        if os.path.exists(log):
            os.remove(log)
        fake = ctypes.WinDLL(fake_dll)
        site = (ctypes.c_ubyte * 2).from_address(fake._handle + fake_rva)
        assert bytes(site) == WANT_BEFORE, bytes(site).hex()
        load_and_wait(mod_dll, site, WANT_AFTER)
        print("OK: 74 07 -> eb 1f at rva 0x%x (stand-in)" % fake_rva)

        with open(log) as f:
            lines = f.read().strip().splitlines()
        prva = [l for l in lines if l.startswith("patched rva 0x")]
        assert prva, "no 'patched rva' line in %r" % lines
        assert int(prva[-1].split()[-1], 16) == fake_rva, prva[-1]
        print("OK: %s" % prva[-1])

        # Frame cap: start the stand-in's render loop (its device creation
        # then exercises the mod's whole hook chain) and measure the rate.
        go = ctypes.c_long.from_address(
            fake._handle + export_rva(fake_dll, "go"))
        presents = ctypes.c_longlong.from_address(
            fake._handle + export_rva(fake_dll, "presents"))
        stop = ctypes.c_long.from_address(
            fake._handle + export_rva(fake_dll, "stop"))
        time.sleep(0.3)  # let patch_thread finish the IAT hook
        go.value = 1
        for _ in range(150):
            if presents.value >= 5:
                break
            time.sleep(0.1)
        else:
            raise AssertionError("device never presented (creation failed?)")
        first, t0 = presents.value, time.time()
        time.sleep(2.0)
        rate = (presents.value - first) / (time.time() - t0)
        assert 45 <= rate <= 75, "frame cap broken: %.1f fps" % rate
        print("OK: present rate %.1f fps (capped)" % rate)

        for _ in range(120):
            m = re.search(r"paced \d+ frames in (\d+)ms",
                          open(log).read())
            if m:
                break
            time.sleep(0.1)
        else:
            raise AssertionError("no pacing stats line in sv_novsync.log")
        want = int(m.group(0).split()[1]) * 1000.0 / 60.0
        ms = int(re.search(r"in (\d+)ms", m.group(0)).group(1))
        assert abs(ms - want) <= 0.15 * want, \
            "stats line: %s (want ~%dms)" % (m.group(0), int(want))
        print("OK: %s" % m.group(0))
        stop.value = 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
