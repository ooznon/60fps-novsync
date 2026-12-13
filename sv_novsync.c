/*
 * sv_novsync - removes the vsync frame of input latency from SOUND VOLTEX NABLA.
 *
 * NABLA builds its D3DPRESENT_PARAMETERS with D3DPRESENT_INTERVAL_ONE and only
 * swaps to D3DPRESENT_INTERVAL_IMMEDIATE when the target framerate does not
 * match the display refresh, so fullscreen 60fps on a 60Hz panel waits for
 * vblank and costs a frame. konasute (sv6c.exe) does not do this - it paces
 * frames in software ("[Warning] Use Software V-Sync -> %.2f fps",
 * UsePrimaryDisplayRefreshRateFlg=0) and so has no such latency.
 *
 * This DLL does what konasute does, in three steps:
 *  1. signature-scan rewrite of the `je` that skips the immediate-present path
 *     into an unconditional `jmp` (see find_site);
 *  2. a frame cap: with vsync gone nothing paces the game's per-frame logic
 *     (it ran at ~800fps and played like flash), so the mod wraps
 *     IDirect3DSwapChain9::Present - the call the game flips its backbuffer
 *     with, spice2x logs it as "WrappedIDirect3DSwapChain9::Present" - and
 *     sleeps to the next 1/60s deadline *after* the frame is on screen. The
 *     sleep sits exactly where the vblank wait used to block, so the cap
 *     costs no latency: input-to-display is just render time;
 *  3. the two extra branch flips of patcher.573.moe's "Valkyrie Mode 60Hz"
 *     memory patch (its third flip is the vsync site of step 1, already
 *     covered): one in dll_entry_init's boot code, one in InitD3D's frame
 *     time (see find_valk_boot / find_valk_frame). Doing them here lets the
 *     patcher option stay off - which also keeps spice2x's "bad patch"
 *     complaint away - and the log ends the setup with
 *     "Valkyrie Mode 60Hz active".
 *
 * The site is found by signature, not by address: the `74 rr / 83 7C 24 dd ii /
 * 75 rr` branch whose jne-target block holds a RIP-relative lea of the
 * "Using D3DPRESENT_INTERVAL_IMMEDIATE" log string. Unique on KFC-2026071400,
 * KFC-2026080500 and KFC-2026102700. If a game update moves it, nothing is
 * written and sv_novsync.log (next to this DLL) says why.
 *
 * The scan runs against the game's file on disk, mapped as an image, not the
 * loaded module: spice2x's patch manager rewrites soundvoltex.dll in memory
 * after load, and that rewrite is what made an in-memory scan miss on
 * 2026102700 while the file still held the exact signature. The RVA it finds
 * is then patched in the loaded module.
 *
 * Hook chain (every link saves and calls the previous holder of the slot, so
 * spice2x's own hooks keep working underneath):
 *   IAT Direct3DCreate9Ex -> IDirect3D9Ex::CreateDeviceEx (vtable slot 20)
 *   -> device GetSwapChain(0) -> IDirect3DSwapChain9::Present (slot 3).
 * Slot numbers verified against d3d9.h by pointer-to-member offset, calibrated
 * on Present=17 / EndScene=42 / CreateQuery=118.
 *
 * Build:  zig cc -target x86_64-windows-gnu -shared -Os -o sv_novsync.dll sv_novsync.c
 * Use:    spice64.exe -k sv_novsync.dll ...   (spice2x "Inject DLL Hooks")
 * Test:   python test.py
 */
#include <windows.h>
#include <d3d9.h>
#include <string.h>

#define MOD_NAME L"soundvoltex.dll"
#define NEEDLE   "Using D3DPRESENT_INTERVAL_IMMEDIATE"
#define NEEDLE_N (sizeof(NEEDLE) - 1)
#define BLOCK    0x40 /* how far past the jne target we look for the lea */
#define STR_KBT  "kbt.dll" /* boot code loads it right after patch site 1 */

#define FPS_CAP        60
#define CAP_FRAMES     300 /* paced frames between rate log lines */
#define IDX_CREATE_DEV 20  /* IDirect3D9Ex::CreateDeviceEx */
#define IDX_SWAP_PRE   3   /* IDirect3DSwapChain9::Present */

enum { ST_OK = 0, ST_NOSTR, ST_NOSITE, ST_MULTI, ST_NOMAP };

static int rel32(const BYTE *p)
{
    unsigned u = (unsigned)p[0] | (unsigned)p[1] << 8 |
                 (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
    return (int)u;
}

/* Section i of the mapped image, clamped to the bytes the loader committed. */
static void sec_range(BYTE *mod, IMAGE_NT_HEADERS *nt, DWORD i,
                      BYTE **out, SIZE_T *len)
{
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt) + i;
    DWORD imgs = nt->OptionalHeader.SizeOfImage;
    SIZE_T n = sec->Misc.VirtualSize;

    *out = NULL;
    *len = 0;
    if (sec->VirtualAddress >= imgs) return;
    if (sec->SizeOfRawData > n) n = sec->SizeOfRawData;
    if (n > imgs - sec->VirtualAddress) n = imgs - sec->VirtualAddress;
    if (!n) return;
    *out = mod + sec->VirtualAddress;
    *len = n;
}

/* Returns the site's RVA so it can be applied to a different base (the loaded
 * module) than the one it was scanned from (the file mapping). */
static int find_site(BYTE *mod, IMAGE_NT_HEADERS *nt, SIZE_T *rva_out)
{
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    DWORD ns = nt->FileHeader.NumberOfSections;
    BYTE *str = NULL, *site = NULL;
    DWORD i;
    int hits = 0;
    BYTE *s;
    SIZE_T n, j;

    for (i = 0; i < ns && !str; i++) {
        sec_range(mod, nt, i, &s, &n);
        for (j = 0; j + NEEDLE_N <= n; j++)
            if (s[j] == NEEDLE[0] && !memcmp(s + j, NEEDLE, NEEDLE_N)) {
                str = s + j;
                break;
            }
    }
    if (!str) return ST_NOSTR;

    /* 74 rr  83 7C 24 dd ii  75 rr : je over a cmp, then jne out of the block */
    for (i = 0; i < ns; i++) {
        sec_range(mod, nt, i, &s, &n);
        for (j = 0; j + 9 <= n; j++) {
            BYTE *p = s + j, *t, *q;
            int k, ok = 0;

            if (p[0] != 0x74 || p[2] != 0x83 || p[3] != 0x7C ||
                p[4] != 0x24 || p[7] != 0x75)
                continue;
            t = p + 9 + (signed char)p[8];
            if (t < s || t + BLOCK > s + n) continue;
            for (k = 0; k + 7 <= BLOCK; k++) {
                q = t + k;
                if (q[0] < 0x48 || q[0] > 0x4F || q[1] != 0x8D ||
                    (q[2] & 0xC7) != 0x05)
                    continue;
                if (q + 7 + rel32(q + 3) == str) {
                    ok = 1;
                    break;
                }
            }
            if (ok && ++hits > 1) return ST_MULTI;
            if (ok) site = p;
        }
    }
    if (!site) return ST_NOSITE;
    *rva_out = (SIZE_T)(site - mod);
    return ST_OK;
}

/* Valkyrie patch site 1: dll_entry_init's `test al,al / je rel8 / call rel32`
 * in front of the first lea of STR_KBT. Inverting it (74 -> 75) is the boot
 * half of patcher.573.moe's "Valkyrie Mode 60Hz" memory patch. */
static int find_valk_boot(BYTE *mod, IMAGE_NT_HEADERS *nt, SIZE_T *rva_out)
{
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    DWORD ns = nt->FileHeader.NumberOfSections;
    BYTE *site = NULL;
    SIZE_T kbt = 0, j;
    DWORD i;
    int hits = 0;

    for (i = 0; i < ns && !kbt; i++) {
        BYTE *s;
        SIZE_T n;
        sec_range(mod, nt, i, &s, &n);
        for (j = 0; j + sizeof(STR_KBT) <= n; j++)
            if (!memcmp(s + j, STR_KBT, sizeof(STR_KBT))) {
                kbt = (SIZE_T)(s + j - mod);
                break;
            }
    }
    if (!kbt) return ST_NOSTR;

    /* 84 c0  74 rr  e8 rel32  48 8d 0d rel32 -> the kbt.dll string */
    for (i = 0; i < ns; i++) {
        BYTE *s;
        SIZE_T n;
        sec_range(mod, nt, i, &s, &n);
        for (j = 0; j + 16 <= n; j++) {
            if (s[j] != 0x84 || s[j + 1] != 0xC0 || s[j + 2] != 0x74 ||
                s[j + 4] != 0xE8 || s[j + 9] != 0x48 || s[j + 10] != 0x8D ||
                s[j + 11] != 0x0D)
                continue;
            if ((SIZE_T)(s + j + 16 + rel32(s + j + 12)) != kbt)
                continue;
            if (++hits > 1) return ST_MULTI;
            site = s + j + 2; /* the 74 */
        }
    }
    if (!site) return ST_NOSITE;
    *rva_out = (SIZE_T)(site - mod);
    return ST_OK;
}

/* Valkyrie patch site 3: InitD3D's frame-time choice, `mov edi,60000 /
 * test al,al / je rel8 / call rel32 / mov ebx,120000`. Inverting the je
 * (74 -> 75) lets the 60Hz frame time win on Valkyrie (120Hz) hardware. */
static int find_valk_frame(BYTE *mod, IMAGE_NT_HEADERS *nt, SIZE_T *rva_out)
{
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    DWORD ns = nt->FileHeader.NumberOfSections;
    BYTE *site = NULL;
    SIZE_T j;
    DWORD i;
    int hits = 0;

    for (i = 0; i < ns; i++) {
        BYTE *s;
        SIZE_T n;
        sec_range(mod, nt, i, &s, &n);
        for (j = 0; j + 19 <= n; j++) {
            if (s[j] != 0xBF || s[j + 1] != 0x60 || s[j + 2] != 0xEA ||
                s[j + 3] || s[j + 4] ||                 /* mov edi,60000 */
                s[j + 5] != 0x84 || s[j + 6] != 0xC0 || /* test al,al */
                s[j + 7] != 0x74 || s[j + 9] != 0xE8 || /* je, call */
                s[j + 14] != 0xBB || s[j + 15] != 0xC0 ||
                s[j + 16] != 0xD4 || s[j + 17] != 0x01 || s[j + 18])
                continue;                               /* mov ebx,120000 */
            if (++hits > 1) return ST_MULTI;
            site = s + j + 7; /* the 74 */
        }
    }
    if (!site) return ST_NOSITE;
    *rva_out = (SIZE_T)(site - mod);
    return ST_OK;
}

static const char *why(int st)
{
    switch (st) {
    case ST_NOSTR:  return "log string missing (game updated?)";
    case ST_NOSITE: return "patch site not found (game updated?)";
    case ST_NOMAP:  return "cannot map game dll for scanning";
    default:        return "patch site ambiguous (game updated?)";
    }
}

static void put_hex(char *d, unsigned v)
{
    int i;

    d[0] = '0';
    d[1] = 'x';
    for (i = 0; i < 8; i++)
        d[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15];
    d[10] = 0;
}

static void hexstr(char *d, const BYTE *p, int cnt)
{
    int i;

    for (i = 0; i < cnt; i++) {
        d[2 * i] = "0123456789abcdef"[p[i] >> 4];
        d[2 * i + 1] = "0123456789abcdef"[p[i] & 15];
    }
    d[2 * cnt] = 0;
}

/* One line appended to sv_novsync.log next to this DLL: the only way to tell
 * a version mismatch from a patch that ran but did not help. */
static void log_line(const char *msg)
{
    WCHAR path[MAX_PATH], *name;
    HMODULE self;
    DWORD n, wrote;
    HANDLE f;
    size_t i;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(void *)log_line, &self))
        return;
    n = GetModuleFileNameW(self, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    name = path;
    for (i = 0; path[i]; i++)
        if (path[i] == L'\\' || path[i] == L'/') name = path + i + 1;
    lstrcpyW(name, L"sv_novsync.log");

    n = (DWORD)lstrlenA(msg);
    f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    WriteFile(f, msg, n, &wrote, NULL);
    WriteFile(f, "\r\n", 2, &wrote, NULL);
    CloseHandle(f);
}

/* Map the game's file on disk as an image (same layout the loader uses) and
 * run `fn` over it; the loaded copy may already have been rewritten by
 * spice2x, the pristine file is what the signatures match. Returns the site's
 * RVA so it can be applied to the loaded module. */
static int scan_file(BYTE *mod, int (*fn)(BYTE *, IMAGE_NT_HEADERS *, SIZE_T *),
                     SIZE_T *rva_out)
{
    WCHAR path[MAX_PATH];
    IMAGE_NT_HEADERS *nt;
    BYTE *view = NULL;
    HANDLE hf = INVALID_HANDLE_VALUE, hm = NULL;
    DWORD n;
    int st = ST_NOMAP;

    n = GetModuleFileNameW((HMODULE)(void *)mod, path, MAX_PATH);
    if (n && n < MAX_PATH) {
        hf = CreateFileW(path, GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE |
                         FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, 0, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            hm = CreateFileMappingW(hf, NULL, PAGE_READONLY | SEC_IMAGE,
                                    0, 0, NULL);
            if (hm) {
                view = MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0);
                if (view) {
                    nt = (IMAGE_NT_HEADERS *)(view +
                          ((IMAGE_DOS_HEADER *)view)->e_lfanew);
                    st = fn(view, nt, rva_out);
                }
            }
        }
    }
    if (view) UnmapViewOfFile(view);
    if (hm) CloseHandle(hm);
    if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
    return st;
}

/* ------------------------------- frame cap ------------------------------- */

static LARGE_INTEGER qpc_hz, qpc_next, qpc_start;
static volatile LONG cap_n;  /* frames that consumed a deadline (slept) */
static volatile LONG pres_n; /* every present on the hooked swapchain */
static volatile LONG skip_n; /* presents that returned without sleeping */

static HRESULT (WINAPI *p_create9)(UINT, IDirect3D9Ex **);
static HRESULT (WINAPI *p_dev_ex)(IDirect3D9Ex *, UINT, D3DDEVTYPE, HWND, DWORD,
                                  D3DPRESENT_PARAMETERS *, D3DDISPLAYMODEEX *,
                                  IDirect3DDevice9Ex **);
static HRESULT (WINAPI *p_swap_present)(IDirect3DSwapChain9 *, const RECT *,
                                        const RECT *, HWND, const RGNDATA *,
                                        DWORD);

static HRESULT WINAPI hk_swap_present(IDirect3DSwapChain9 *sc, const RECT *src,
                                      const RECT *dst, HWND hwnd,
                                      const RGNDATA *dirty, DWORD flags);

static char *append_str(char *d, const char *s)
{
    while ((*d++ = *s++))
        ;
    return d - 1;
}

static char *append_num(char *d, long long v)
{
    char t[24];
    int i = 0, j = 0;
    unsigned long long u;

    if (v < 0) { *d++ = '-'; u = (unsigned long long)(-v); }
    else u = (unsigned long long)v;
    if (!u) { d[0] = '0'; d[1] = 0; return d + 1; }
    while (u) { t[i++] = (char)('0' + u % 10); u /= 10; }
    while (i) d[j++] = t[--i];
    d[j] = 0;
    return d + j;
}

/* Sleep to the next 1/FPS_CAP deadline right after the frame is on screen -
 * exactly where the vblank wait used to block, so capping costs no latency.
 * A deadline is only consumed once per period, so extra presents (sub screen,
 * spice2x overlay) inside the same period return without sleeping.
 * Returns 1 if this present slept, 0 if it was not due yet (skip_n counts the
 * latter: a healthy single presenter is always due, since each frame starts at
 * the deadline; skips mean a second presenter is running on this object). */
static int pace(void)
{
    LARGE_INTEGER now;
    long long period, rem, ms, n, elapsed;
    char msg[96], *d;

    period = qpc_hz.QuadPart / FPS_CAP;
    QueryPerformanceCounter(&now);
    if (now.QuadPart < qpc_next.QuadPart)
        return 0; /* not due yet */
    if (!qpc_next.QuadPart) {
        qpc_next = now;
        qpc_start = now;
    }
    qpc_next.QuadPart += period;
    if (now.QuadPart > qpc_next.QuadPart + 3 * period)
        qpc_next.QuadPart = now.QuadPart + period; /* hitch: resync */
    for (;;) {
        QueryPerformanceCounter(&now);
        rem = qpc_next.QuadPart - now.QuadPart;
        if (rem <= 0) break;
        ms = rem * 1000 / qpc_hz.QuadPart;
        Sleep(ms > 1 ? (DWORD)(ms - 1) : 0); /* spin the last <=1 ms */
    }

    n = InterlockedIncrement(&cap_n);
    if (n == 1)
        log_line("60fps cap active");
    if (n % CAP_FRAMES == 0) {
        QueryPerformanceCounter(&now);
        elapsed = (now.QuadPart - qpc_start.QuadPart) * 1000 / qpc_hz.QuadPart;
        d = append_str(msg, "paced ");
        d = append_num(d, n);
        d = append_str(d, " frames in ");
        d = append_num(d, elapsed);
        d = append_str(d, "ms, presented ");
        d = append_num(d, pres_n);
        d = append_str(d, ", skipped ");
        d = append_num(d, skip_n);
        log_line(msg);
    }
    return 1;
}

static HRESULT WINAPI hk_swap_present(IDirect3DSwapChain9 *sc, const RECT *src,
                                      const RECT *dst, HWND hwnd,
                                      const RGNDATA *dirty, DWORD flags)
{
    HRESULT hr = p_swap_present(sc, src, dst, hwnd, dirty, flags);
    InterlockedIncrement(&pres_n);
    if (!pace())
        InterlockedIncrement(&skip_n);
    return hr;
}

static void hook_present(IDirect3DSwapChain9 *sc)
{
    void **vt = *(void ***)sc;
    DWORD old;

    if (vt[IDX_SWAP_PRE] == (void *)hk_swap_present) return;
    if (!VirtualProtect(&vt[IDX_SWAP_PRE], sizeof(void *), PAGE_READWRITE,
                        &old)) {
        log_line("VirtualProtect(swapchain vtable) failed");
        return;
    }
    p_swap_present = (void *)vt[IDX_SWAP_PRE];
    vt[IDX_SWAP_PRE] = (void *)hk_swap_present;
    VirtualProtect(&vt[IDX_SWAP_PRE], sizeof(void *), old, &old);
}

static HRESULT WINAPI hk_dev_ex(IDirect3D9Ex *d3d, UINT adapter, D3DDEVTYPE type,
                                HWND focus, DWORD flags,
                                D3DPRESENT_PARAMETERS *pp,
                                D3DDISPLAYMODEEX *mode,
                                IDirect3DDevice9Ex **out)
{
    IDirect3DSwapChain9 *sc = NULL;
    HRESULT hr;

    if (!p_dev_ex) return E_FAIL;
    hr = p_dev_ex(d3d, adapter, type, focus, flags, pp, mode, out);
    if (FAILED(hr) || !out || !*out) return hr;
    /* The game flips frames through swapchain 0's Present (spice2x logs it as
     * WrappedIDirect3DSwapChain9::Present), so that is the call to pace. */
    if (SUCCEEDED((*out)->lpVtbl->GetSwapChain(*out, 0, &sc)) && sc) {
        hook_present(sc);
        sc->lpVtbl->Release(sc);
    } else {
        log_line("GetSwapChain(0) failed");
    }
    return hr;
}

static HRESULT WINAPI hk_create9(UINT sdk, IDirect3D9Ex **out)
{
    void **vt;
    DWORD old;
    HRESULT hr;

    if (!p_create9) return E_FAIL;
    hr = p_create9(sdk, out);
    if (FAILED(hr) || !out || !*out) return hr;
    vt = *(void ***)*out;
    if (vt[IDX_CREATE_DEV] != (void *)hk_dev_ex &&
        VirtualProtect(&vt[IDX_CREATE_DEV], sizeof(void *), PAGE_READWRITE,
                       &old)) {
        p_dev_ex = (void *)vt[IDX_CREATE_DEV];
        vt[IDX_CREATE_DEV] = (void *)hk_dev_ex;
        VirtualProtect(&vt[IDX_CREATE_DEV], sizeof(void *), old, &old);
    }
    return hr;
}

/* Replace the game module's Direct3DCreate9Ex import with ours, keeping the
 * previous IAT value (spice2x's hook, if any) as the one we call through. */
static int iat_hook_create9(BYTE *mod, IMAGE_NT_HEADERS *nt)
{
    IMAGE_IMPORT_DESCRIPTOR *imp;
    DWORD dir = nt->OptionalHeader.DataDirectory[
        IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;

    if (!dir) return 0;
    for (imp = (IMAGE_IMPORT_DESCRIPTOR *)(mod + dir); imp->Name; imp++) {
        IMAGE_THUNK_DATA *ft = (IMAGE_THUNK_DATA *)(mod + imp->FirstThunk);
        IMAGE_THUNK_DATA *ot = imp->OriginalFirstThunk
            ? (IMAGE_THUNK_DATA *)(mod + imp->OriginalFirstThunk) : ft;
        for (; ot->u1.AddressOfData; ft++, ot++) {
            IMAGE_IMPORT_BY_NAME *nm;
            DWORD old;

            if (IMAGE_SNAP_BY_ORDINAL(ot->u1.Ordinal)) continue;
            nm = (IMAGE_IMPORT_BY_NAME *)(mod + ot->u1.AddressOfData);
            if (lstrcmpA((char *)nm->Name, "Direct3DCreate9Ex")) continue;
            p_create9 = (void *)(ULONG_PTR)ft->u1.Function;
            if (!p_create9) return 0;
            if (!VirtualProtect(&ft->u1.Function, sizeof(ULONG_PTR),
                                PAGE_READWRITE, &old))
                return 0;
            ft->u1.Function = (ULONG_PTR)hk_create9;
            VirtualProtect(&ft->u1.Function, sizeof(ULONG_PTR), old, &old);
            return 1;
        }
    }
    return 0;
}

/* Invert one of the Valkyrie patch's conditional jumps in the loaded image
 * (74 -> 75), or report that the patcher option had already done it (75). */
static void flip_valk_site(BYTE *mod, SIZE_T rva, const char *what)
{
    BYTE *site = mod + rva, op;
    DWORD old;
    char msg[64], *d;

    op = site[0];
    if (op != 0x74 && op != 0x75) {
        d = append_str(msg, what);
        d = append_str(d, " site: ");
        hexstr(d, site, 2);
        log_line(msg);
        return;
    }
    d = append_str(msg, what);
    d = append_str(d, " site rva ");
    put_hex(d, (unsigned)rva);
    d = msg + lstrlenA(msg);
    if (op == 0x74 &&
        VirtualProtect(site, 1, PAGE_EXECUTE_READWRITE, &old)) {
        site[0] = 0x75; /* the inverse branch: 60Hz path on 120Hz Valkyrie */
        FlushInstructionCache(GetCurrentProcess(), site, 1);
        VirtualProtect(site, 1, old, &old);
        d = append_str(d, ": 74->75");
    } else {
        d = append_str(d, op == 0x74 ? ": VirtualProtect failed"
                                     : ": already 75");
    }
    log_line(msg);
}

static DWORD WINAPI patch_thread(void *unused)
{
    HMODULE mod = NULL;
    IMAGE_NT_HEADERS *nt;
    BYTE *site;
    DWORD old, i;
    SIZE_T rva = 0;
    int st, ok, valk;
    BYTE op;
    char msg[96];

    (void)unused;
    /* The game module may already be loaded (late -k) or not yet (early -k). */
    for (i = 0; i < 200 && !mod; i++) {
        mod = GetModuleHandleW(MOD_NAME);
        if (!mod) Sleep(50);
    }
    if (!mod) {
        log_line("soundvoltex.dll never loaded");
        return 0;
    }

    st = scan_file((BYTE *)mod, find_site, &rva);
    if (st != ST_OK) {
        log_line(why(st));
        return 0;
    }

    site = (BYTE *)mod + rva;
    if (!VirtualProtect(site, 2, PAGE_EXECUTE_READWRITE, &old)) {
        log_line("VirtualProtect failed");
        return 0;
    }
    /* The file held 74 rr ... 75 rr; accept the opcode only if the loaded
     * image still has a conditional jump there (spice2x may have flipped it),
     * and take the jump target from the loaded jne, not the file's. */
    op = site[0];
    ok = (op == 0x74 || op == 0x75) && site[7] == 0x75;
    if (ok) {
        int rel = 7 + (signed char)site[8];
        ok = rel >= -128 && rel <= 127;
        if (ok) {
            site[0] = 0xEB;
            site[1] = (BYTE)rel; /* jmp to the immediate path the jne targets */
            FlushInstructionCache(GetCurrentProcess(), site, 2);
        }
    }
    VirtualProtect(site, 2, old, &old);

    if (!ok) {
        lstrcpyA(msg, "memory site: ");
        hexstr(msg + 13, site, 9);
        log_line(msg);
        return 0;
    }
    if (op != 0x74) {
        lstrcpyA(msg, "memory opcode was 0x");
        hexstr(msg + 20, &op, 1);
        log_line(msg);
    }
    lstrcpyA(msg, "patched rva ");
    put_hex(msg + 12, (unsigned)rva);
    log_line(msg);

    /* The patcher's "Valkyrie Mode 60Hz" flips two more branches besides the
     * vsync site above; do them here so that patch option can stay off (which
     * also keeps spice2x's "bad patch" check quiet about the shared site). */
    valk = 0;
    st = scan_file((BYTE *)mod, find_valk_boot, &rva);
    if (st == ST_OK) {
        flip_valk_site((BYTE *)mod, rva, "valkyrie boot");
        valk++;
    } else {
        lstrcpyA(msg, "valkyrie boot: ");
        lstrcatA(msg, why(st));
        log_line(msg);
    }
    st = scan_file((BYTE *)mod, find_valk_frame, &rva);
    if (st == ST_OK) {
        flip_valk_site((BYTE *)mod, rva, "valkyrie frametime");
        valk++;
    } else {
        lstrcpyA(msg, "valkyrie frametime: ");
        lstrcatA(msg, why(st));
        log_line(msg);
    }
    if (valk == 2)
        log_line("Valkyrie Mode 60Hz active");

    /* Frame cap, installed now: the game takes seconds to create its device,
     * so the Present hook will be in place from the very first frame. */
    QueryPerformanceFrequency(&qpc_hz);
    {
        HMODULE winmm = LoadLibraryW(L"winmm.dll");
        if (winmm) {
            UINT (WINAPI *tbp)(UINT) =
                (void *)GetProcAddress(winmm, "timeBeginPeriod");
            if (tbp) tbp(1); /* 1 ms Sleep granularity for the cap */
        }
    }
    nt = (IMAGE_NT_HEADERS *)((BYTE *)mod + ((IMAGE_DOS_HEADER *)mod)->e_lfanew);
    if (!iat_hook_create9((BYTE *)mod, nt))
        log_line("iat hook: Direct3DCreate9Ex not found");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    (void)inst;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        CloseHandle(CreateThread(NULL, 0, patch_thread, NULL, 0, NULL));
    return TRUE;
}
