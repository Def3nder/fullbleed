// Win32 services for FullBleed's Blood code: dialogs, clipboard, file drops,
// shell integration and appearance. pkg/ui owns the windows, input and GPU.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

extern void *ui_win_hwnd_for_host(uint64_t host);
// pictures.cpp converts between clipboard bitmaps and PNG.
extern uint8_t *fb_png_from_dib(const uint8_t *dib, size_t size, size_t *out);
extern uint8_t *fb_dib_from_png(const uint8_t *png, size_t size, size_t *out);

#define DROP_MAX 65536u
#define IMAGE_LIMIT (24u * 1024u * 1024u)
#define HTML_LIMIT (1024u * 1024u)
#define PATH_MAX_W 32768

static wchar_t *widen(const uint8_t *s, uint64_t len) {
    if (len > INT32_MAX / 2) return NULL;
    int n = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)len, NULL, 0) : 0;
    if (len && !n) return NULL;
    wchar_t *w = malloc(((size_t)n + 1) * sizeof *w);
    if (!w) return NULL;
    if (n) MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, w, n);
    w[n] = 0;
    return w;
}

// Blood keeps one spelling of a path, with forward slashes.
static wchar_t *widen_path(const uint8_t *s, uint64_t len) {
    wchar_t *w = widen(s, len);
    for (wchar_t *p = w; p && *p; p++) if (*p == L'/') *p = L'\\';
    return w;
}

static uint64_t narrow(const wchar_t *w, uint8_t *out, uint64_t cap, bool path) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 1 || (uint64_t)n > cap) return 0;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)out, n, NULL, NULL);
    if (path) for (int i = 0; i < n; i++) if (out[i] == '\\') out[i] = '/';
    return (uint64_t)n - 1;
}

// ---------------------------------------------------------------------------
// File drops. One pending drop survives until Blood has validated it.
static char *drop;
static size_t drop_size;

static bool drop_path(const wchar_t *path) {
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, NULL, 0, NULL, NULL);
    if (n <= 1 || drop_size + 12 + 3 * (size_t)n > DROP_MAX) return false;
    char *utf8 = malloc((size_t)n);
    if (!utf8) return false;
    WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, n, NULL, NULL);
    drop_size += (size_t)sprintf(drop + drop_size, "file:///");
    for (char *p = utf8; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\\') c = '/';
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-._~/:", c);
        if (plain) drop[drop_size++] = (char)c;
        else drop_size += (size_t)sprintf(drop + drop_size, "%%%02X", c);
    }
    drop_size += (size_t)sprintf(drop + drop_size, "\r\n");
    free(utf8);
    return true;
}

static LRESULT CALLBACK drop_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    (void)data;
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, drop_proc, id);
    if (msg != WM_DROPFILES) return DefSubclassProc(hwnd, msg, wp, lp);
    HDROP files = (HDROP)wp;
    wchar_t *path = drop ? NULL : malloc(PATH_MAX_W * sizeof *path);
    if (path && (drop = malloc(DROP_MAX + 1))) {
        bool ok = true;
        UINT count = DragQueryFileW(files, 0xffffffffu, NULL, 0);
        for (UINT i = 0; ok && i < count; i++)
            ok = DragQueryFileW(files, i, path, PATH_MAX_W) && drop_path(path);
        // Report a partial or oversized list as an unusable drop.
        if (!ok) drop_size = (size_t)sprintf(drop, "invalid:");
    }
    free(path);
    DragFinish(files);
    return 0;
}

uint64_t fb_desktop_drop(uint8_t *out, uint64_t cap) {
    size_t n = drop_size;
    if (n && cap >= n) {
        memcpy(out, drop, n);
        free(drop);
        drop = NULL;
        drop_size = 0;
    }
    return n;
}

// Windows draws its own caption. Use the per-frame call to attach file drops
// to each window that pkg/ui has opened.
uint64_t fb_desktop_frame(uint64_t host, uint64_t height, uint64_t buttons, uint64_t op) {
    (void)height; (void)buttons; (void)op;
    HWND hwnd = ui_win_hwnd_for_host(host);
    DWORD_PTR data;
    if (hwnd && !GetWindowSubclass(hwnd, drop_proc, 1, &data)) {
        SetWindowSubclass(hwnd, drop_proc, 1, 0);
        DragAcceptFiles(hwnd, TRUE);
    }
    return 0;
}

void fb_desktop_activate(uint64_t host, const uint8_t *token, uint64_t len) {
    (void)token; (void)len;
    HWND hwnd = ui_win_hwnd_for_host(host);
    if (!hwnd) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
}

// IMM32 composition is handled in pkg/ui. It has no surrounding-text request.
void fb_desktop_surrounding(uint64_t host, const uint8_t *text, uint64_t len, uint64_t cursor, uint64_t anchor, uint64_t generation) {
    (void)host; (void)text; (void)len; (void)cursor; (void)anchor; (void)generation;
}

// pkg/ui publishes its controls through UI Automation.
uint64_t fb_desktop_access_enabled(void) { return 0; }
uint64_t fb_desktop_access_focus(uint64_t host) {
    HWND hwnd = ui_win_hwnd_for_host(host);
    return hwnd && GetForegroundWindow() == hwnd;
}
uint64_t fb_desktop_access_update(const uint8_t *body, uint64_t body_len, const uint8_t *title, uint64_t title_len,
    const uint8_t *labels, uint64_t labels_len, uint64_t tab, uint64_t rev, uint64_t anchor, uint64_t caret,
    uint64_t writing, uint64_t *reply, uint64_t count) {
    (void)body; (void)body_len; (void)title; (void)title_len; (void)labels; (void)labels_len; (void)tab;
    (void)rev; (void)anchor; (void)caret; (void)writing; (void)reply; (void)count;
    return 0;
}

// ---------------------------------------------------------------------------
// Clipboard. Text goes through pkg/ui. These add images and HTML.
static struct { uint8_t *data; size_t size; } paste;

static bool open_clipboard(HWND hwnd) {
    for (DWORD wait = 1; wait <= 32; wait *= 2) {
        if (OpenClipboard(hwnd)) return true;
        Sleep(wait);
    }
    return false;
}

static uint8_t *clipboard_bytes(UINT format, size_t limit, size_t *size) {
    HANDLE h = GetClipboardData(format);
    size_t n = h ? GlobalSize(h) : 0;
    const void *src = n && n <= limit ? GlobalLock(h) : NULL;
    uint8_t *copy = src ? malloc(n + 1) : NULL;
    if (copy) {
        memcpy(copy, src, n);
        copy[n] = 0;
        *size = n;
    }
    if (src) GlobalUnlock(h);
    return copy;
}

static HGLOBAL global_copy(const void *data, size_t size, bool terminate) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, size + (terminate ? 1 : 0));
    char *p = h ? GlobalLock(h) : NULL;
    if (!p) { if (h) GlobalFree(h); return NULL; }
    memcpy(p, data, size);
    if (terminate) p[size] = 0;
    GlobalUnlock(h);
    return h;
}

static bool put_clipboard(UINT format, HGLOBAL h) {
    if (h && SetClipboardData(format, h)) return true;
    if (h) GlobalFree(h);
    return false;
}

// CF_HTML prefixes the document with byte offsets of the copied fragment.
static void take_fragment(uint8_t *text, size_t size) {
    const char *a = strstr((char *)text, "StartFragment:"), *b = strstr((char *)text, "EndFragment:");
    long long start = a ? strtoll(a + 14, NULL, 10) : -1, end = b ? strtoll(b + 12, NULL, 10) : -1;
    if (start >= 0 && end > start && (size_t)end <= size && end - start <= HTML_LIMIT) {
        memmove(text, text + start, (size_t)(end - start));
        paste.data = text;
        paste.size = (size_t)(end - start);
    } else free(text);
}

// Office and spreadsheets offer a bitmap beside their text. Only prefer the
// picture when the source has no text at all, as for a screenshot.
uint64_t fb_desktop_paste(uint64_t host, uint64_t *kind, uint64_t count) {
    free(paste.data);
    memset(&paste, 0, sizeof paste);
    HWND hwnd = ui_win_hwnd_for_host(host);
    if (!hwnd || !count || !open_clipboard(hwnd)) return 0;
    UINT png = RegisterClipboardFormatW(L"PNG"), html = RegisterClipboardFormatW(L"HTML Format");
    size_t n = 0;
    kind[0] = 0;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        if (IsClipboardFormatAvailable(png) && (paste.data = clipboard_bytes(png, IMAGE_LIMIT, &n))) paste.size = n;
        if (!paste.data && IsClipboardFormatAvailable(CF_DIB)) {
            uint8_t *dib = clipboard_bytes(CF_DIB, 160u * 1024u * 1024u, &n);
            if (dib) paste.data = fb_png_from_dib(dib, n, &paste.size);
            free(dib);
        }
    }
    if (!paste.data && IsClipboardFormatAvailable(html)) {
        uint8_t *text = clipboard_bytes(html, HTML_LIMIT + 65536, &n);
        if (text) take_fragment(text, n);
        kind[0] = 1;
    }
    CloseClipboard();
    return paste.size;
}

uint64_t fb_desktop_take_paste(uint8_t *out, uint64_t cap) {
    size_t n = out && cap == paste.size ? paste.size : 0;
    if (n) memcpy(out, paste.data, n);
    free(paste.data);
    memset(&paste, 0, sizeof paste);
    return n;
}

uint64_t fb_desktop_copy_png(uint64_t host, const uint8_t *data, uint64_t len) {
    HWND hwnd = ui_win_hwnd_for_host(host);
    if (!hwnd || !len || len > IMAGE_LIMIT) return 0;
    size_t size = 0;
    uint8_t *dib = fb_dib_from_png(data, len, &size);
    bool ok = false;
    if (open_clipboard(hwnd)) {
        if (EmptyClipboard()) {
            ok = put_clipboard(RegisterClipboardFormatW(L"PNG"), global_copy(data, len, false));
            if (dib) ok |= put_clipboard(CF_DIB, global_copy(dib, size, false));
        }
        CloseClipboard();
    }
    free(dib);
    return ok;
}

uint64_t blood_ui_clipboard_write_html(uint64_t host, const uint8_t *text, uint64_t len, const uint8_t *html, uint64_t html_len) {
    HWND hwnd = ui_win_hwnd_for_host(host);
    wchar_t *plain = hwnd ? widen(text, len) : NULL;
    if (!plain) return 0;
    if (!len || !html || html_len > 16u * 1024u * 1024u) html_len = 0;
    bool ok = false;
    if (open_clipboard(hwnd)) {
        if (EmptyClipboard()) {
            ok = put_clipboard(CF_UNICODETEXT, global_copy(plain, (wcslen(plain) + 1) * sizeof *plain, false));
            char *rich = ok && html_len ? malloc(html_len + 256) : NULL;
            if (rich) {
                static const char before[] = "<html><body><!--StartFragment-->", after[] = "<!--EndFragment--></body></html>";
                const unsigned head = 97;
                unsigned start = head + sizeof before - 1, end = start + (unsigned)html_len, total = end + sizeof after - 1;
                int n = sprintf(rich, "Version:0.9\r\nStartHTML:%08u\r\nEndHTML:%08u\r\nStartFragment:%08u\r\nEndFragment:%08u\r\n%s",
                    head, total, start, end, before);
                if ((unsigned)n == start) {
                    memcpy(rich + n, html, html_len);
                    memcpy(rich + end, after, sizeof after - 1);
                    put_clipboard(RegisterClipboardFormatW(L"HTML Format"), global_copy(rich, total, true));
                }
                free(rich);
            }
        }
        CloseClipboard();
    }
    free(plain);
    return ok;
}

// ---------------------------------------------------------------------------
// Appearance and shell integration.
uint64_t fb_desktop_scheme(void) {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &size);
    return light ? 2 : 1;
}

static bool module_path(wchar_t *path) {
    DWORD n = GetModuleFileNameW(NULL, path, PATH_MAX_W);
    return n && n < PATH_MAX_W;
}

// The console build is fullbleed.com, next to the windowed FullBleed.exe.
static bool sibling(wchar_t *path, const wchar_t *ext) {
    wchar_t *dot = wcsrchr(path, L'.');
    if (!dot || wcslen(dot) != 4) return false;
    if (!_wcsicmp(dot, ext)) return true;
    wchar_t old[5];
    wcscpy(old, dot);
    wcscpy(dot, ext);
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return true;
    wcscpy(dot, old);
    return false;
}

static bool browser_path(wchar_t *path) {
    static const wchar_t *const keys[] = {
        L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\msedge.exe",
        L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\chrome.exe",
    };
    HKEY roots[] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };
    for (int i = 0; i < 4; i++) {
        DWORD size = PATH_MAX_W * sizeof *path;
        if (!RegGetValueW(roots[i % 2], keys[i / 2], NULL, RRF_RT_REG_SZ, NULL, path, &size) &&
            GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return true;
    }
    return false;
}

// 0 is the command-line path, 1 the temporary folder and 2 a browser that
// can turn a local page into a PDF.
uint64_t fb_desktop_location(uint64_t kind, uint8_t *out, uint64_t cap) {
    wchar_t *path = malloc(PATH_MAX_W * sizeof *path);
    if (!path) return 0;
    bool ok = false;
    if (kind == 0 && (ok = module_path(path))) sibling(path, L".com");
    if (kind == 1) { DWORD n = GetTempPathW(PATH_MAX_W, path); ok = n && n < PATH_MAX_W; }
    if (kind == 2) ok = browser_path(path);
    uint64_t n = ok ? narrow(path, out, cap, true) : 0;
    free(path);
    return n;
}

static bool shell_open(const wchar_t *target) {
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool ok = (INT_PTR)ShellExecuteW(NULL, L"open", target, NULL, NULL, SW_SHOWNORMAL) > 32;
    if (SUCCEEDED(com)) CoUninitialize();
    return ok;
}

// Never hand a path or an arbitrary protocol from a document to the shell.
uint64_t fb_desktop_open(const uint8_t *url, uint64_t len) {
    if (len < 8 || (_strnicmp((const char *)url, "http://", 7) && _strnicmp((const char *)url, "https://", 8) &&
        _strnicmp((const char *)url, "mailto:", 7))) return 0;
    wchar_t *w = widen(url, len);
    bool ok = w && wcslen(w) && shell_open(w);
    free(w);
    return ok;
}

uint64_t fb_desktop_reveal(const uint8_t *path, uint64_t len) {
    wchar_t *w = widen_path(path, len);
    if (!w) return 0;
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    PIDLIST_ABSOLUTE item = NULL;
    bool ok = SUCCEEDED(SHParseDisplayName(w, NULL, &item, 0, NULL)) && SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, NULL, 0));
    CoTaskMemFree((void *)item);
    if (SUCCEEDED(com)) CoUninitialize();
    free(w);
    return ok;
}

static bool set_text(const wchar_t *key, const wchar_t *name, const wchar_t *value) {
    return !RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, value, (DWORD)((wcslen(value) + 1) * sizeof *value));
}

// Register for this user only. Windows reserves the final choice of a default
// app for the person, so finish on the matching Settings page.
uint64_t fb_desktop_register(uint64_t settings) {
    wchar_t *path = malloc(PATH_MAX_W * sizeof *path), *command = malloc((PATH_MAX_W + 32) * sizeof *command);
    bool ok = path && command && module_path(path);
    if (ok) {
        sibling(path, L".exe");
        swprintf(command, PATH_MAX_W + 32, L"\"%ls\" \"%%1\"", path);
        ok = set_text(L"Software\\Classes\\FullBleed.Markdown", NULL, L"Markdown document") &&
            set_text(L"Software\\Classes\\FullBleed.Markdown\\shell\\open\\command", NULL, command) &&
            set_text(L"Software\\Classes\\fullbleed", NULL, L"URL:FullBleed theme") &&
            set_text(L"Software\\Classes\\fullbleed", L"URL Protocol", L"") &&
            set_text(L"Software\\Classes\\fullbleed\\shell\\open\\command", NULL, command) &&
            set_text(L"Software\\FullBleed\\Capabilities", L"ApplicationName", L"FullBleed") &&
            set_text(L"Software\\FullBleed\\Capabilities", L"ApplicationDescription", L"Markdown editor and viewer") &&
            set_text(L"Software\\RegisteredApplications", L"FullBleed", L"Software\\FullBleed\\Capabilities");
        swprintf(command, PATH_MAX_W + 32, L"\"%ls\",0", path);
        ok = ok && set_text(L"Software\\Classes\\FullBleed.Markdown\\DefaultIcon", NULL, command);
        static const wchar_t *const types[] = { L".md", L".markdown", L".mdown", L".mkd" };
        for (int i = 0; ok && i < 4; i++) {
            wchar_t key[80];
            swprintf(key, 80, L"Software\\Classes\\%ls\\OpenWithProgids", types[i]);
            ok = set_text(key, L"FullBleed.Markdown", L"") &&
                set_text(L"Software\\FullBleed\\Capabilities\\FileAssociations", types[i], L"FullBleed.Markdown");
        }
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
        if (ok && settings) ok = shell_open(L"ms-settings:defaultapps?registeredAppUser=FullBleed");
    }
    free(path);
    free(command);
    return ok;
}

// ---------------------------------------------------------------------------
// Native file dialogs. Kinds are open, folder, save Markdown, HTML and PDF.
// Return the path's length, zero after Cancel, or UINT64_MAX on failure.
uint64_t fb_desktop_dialog(uint64_t kind, const uint8_t *start, uint64_t len, uint8_t *out, uint64_t cap) {
    static const COMDLG_FILTERSPEC filters[][2] = {
        { { L"Markdown", L"*.md;*.markdown;*.mdown;*.mkd;*.txt" }, { L"All files", L"*.*" } },
        { { L"HTML", L"*.html;*.htm" }, { L"All files", L"*.*" } },
        { { L"PDF", L"*.pdf" }, { L"All files", L"*.*" } },
    };
    static const wchar_t *const titles[] = { L"Open Markdown", L"Open Folder", L"Save Markdown As", L"Export HTML", L"Save as PDF" };
    static const wchar_t *const types[] = { L"md", L"html", L"pdf" };
    if (kind > 4) return UINT64_MAX;
    HWND owner = GetActiveWindow();
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileDialog *dialog = NULL;
    uint64_t result = UINT64_MAX;
    bool save = kind >= 2;
    if (SUCCEEDED(CoCreateInstance(save ? &CLSID_FileSaveDialog : &CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
        &IID_IFileDialog, (void **)&dialog))) {
        FILEOPENDIALOGOPTIONS options = 0;
        IFileDialog_GetOptions(dialog, &options);
        options |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | (save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST) | (kind == 1 ? FOS_PICKFOLDERS : 0);
        IFileDialog_SetOptions(dialog, options);
        IFileDialog_SetTitle(dialog, titles[kind]);
        if (kind != 1) {
            unsigned type = kind > 2 ? (unsigned)kind - 2 : 0;
            IFileDialog_SetFileTypes(dialog, 2, filters[type]);
            if (save) IFileDialog_SetDefaultExtension(dialog, types[type]);
        }
        wchar_t *path = widen_path(start, len);
        wchar_t *name = path ? wcsrchr(path, L'\\') : NULL;
        if (name) {
            if (save) IFileDialog_SetFileName(dialog, name + 1);
            name[name == path + 2 ? 1 : 0] = 0; // Keep the root in C:\note.md.
            IShellItem *folder = NULL;
            if (SUCCEEDED(SHCreateItemFromParsingName(path, NULL, &IID_IShellItem, (void **)&folder))) {
                IFileDialog_SetFolder(dialog, folder);
                IShellItem_Release(folder);
            }
        }
        free(path);
        HRESULT hr = IFileDialog_Show(dialog, owner);
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) result = 0;
        IShellItem *item = NULL;
        if (SUCCEEDED(hr) && SUCCEEDED(IFileDialog_GetResult(dialog, &item))) {
            wchar_t *chosen = NULL;
            if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &chosen))) {
                uint64_t n = narrow(chosen, out, cap, true);
                if (n) result = n;
                CoTaskMemFree(chosen);
            }
            IShellItem_Release(item);
        }
        IFileDialog_Release(dialog);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return result;
}

// Opening a document from a terminal must not tie up the prompt. Hand the
// same arguments to the windowed executable and let it take the foreground.
uint64_t fb_desktop_relaunch(void) {
    wchar_t *path = malloc(PATH_MAX_W * sizeof *path);
    bool ok = false;
    if (path && module_path(path)) {
        wchar_t *dot = wcsrchr(path, L'.');
        if (dot && !_wcsicmp(dot, L".com") && sibling(path, L".exe")) {
            const wchar_t *line = GetCommandLineW();
            if (*line == L'"') { line = wcschr(line + 1, L'"'); if (line) line++; }
            else line = wcspbrk(line, L" \t");
            size_t size = wcslen(path) + (line ? wcslen(line) : 0) + 3;
            wchar_t *command = malloc(size * sizeof *command);
            if (command) {
                swprintf(command, size, L"\"%ls\"%ls", path, line ? line : L"");
                STARTUPINFOW start = { .cb = sizeof start };
                PROCESS_INFORMATION process;
                ok = CreateProcessW(path, command, NULL, NULL, FALSE, 0, NULL, NULL, &start, &process);
                if (ok) {
                    AllowSetForegroundWindow(process.dwProcessId);
                    CloseHandle(process.hThread);
                    CloseHandle(process.hProcess);
                }
                free(command);
            }
        }
    }
    free(path);
    return ok;
}
