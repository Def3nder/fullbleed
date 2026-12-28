// Exercise the Win32 services against a private window station. It has its own
// clipboard, so a test run never touches what the person has copied.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HWND window;
static int failures;
void *ui_win_hwnd_for_host(uint64_t host) { return host == 1 ? window : NULL; }
void fb_picture_supply(void *, const uint8_t *, uint64_t);
void fb_picture_read(uint64_t job, const uint8_t *path, uint64_t len) { (void)job; (void)path; (void)len; }

uint64_t fb_desktop_drop(uint8_t *, uint64_t);
uint64_t fb_desktop_frame(uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t fb_desktop_paste(uint64_t, uint64_t *, uint64_t);
uint64_t fb_desktop_take_paste(uint8_t *, uint64_t);
uint64_t fb_desktop_copy_png(uint64_t, const uint8_t *, uint64_t);
uint64_t fb_desktop_open(const uint8_t *, uint64_t);
uint64_t blood_ui_clipboard_write_html(uint64_t, const uint8_t *, uint64_t, const uint8_t *, uint64_t);
uint64_t fb_desktop_pipe_open(const uint8_t *, uint64_t);
void fb_desktop_pipe_close(uint64_t);
uint64_t fb_desktop_pipe_pending(uint64_t, uint64_t *, uint64_t);
uint64_t fb_desktop_pipe_take(uint64_t, uint64_t, uint8_t *, uint64_t);
uint64_t fb_desktop_pipe_reply(uint64_t, uint64_t, const uint8_t *, uint64_t);
uint64_t fb_desktop_pipe_call(const uint8_t *, uint64_t, const uint8_t *, uint64_t);
uint64_t fb_desktop_pipe_answer(uint8_t *, uint64_t);
uint64_t fb_picture_start(const uint8_t *, uint64_t, uint64_t, uint64_t);
uint64_t fb_picture_poll(uint64_t, uint64_t, uint64_t *, uint64_t);
void fb_picture_take(uint64_t, uint8_t *, uint64_t);
uint64_t fb_picture_validate(const uint8_t *, uint64_t);
uint8_t *fb_png_from_dib(const uint8_t *, size_t, size_t *);

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)
#define BYTES(s) (const uint8_t *)(s), strlen(s)

static void test_clipboard(void) {
    uint8_t buf[4096];
    uint64_t kind = 9;
    // Another run in this logon session can share the station.
    CHECK(OpenClipboard(window) && EmptyClipboard() && CloseClipboard());
    CHECK(fb_desktop_paste(1, &kind, 1) == 0);
    CHECK(blood_ui_clipboard_write_html(1, BYTES("Gr\xc3\xbc\xc3\x9f" "e"), BYTES("<b>Gr\xc3\xbc\xc3\x9f" "e</b>")));
    uint64_t n = fb_desktop_paste(1, &kind, 1);
    CHECK(kind == 1 && n == 14 && fb_desktop_take_paste(buf, n) == n && !memcmp(buf, "<b>Gr\xc3\xbc\xc3\x9f" "e</b>", n));
    CHECK(fb_desktop_take_paste(buf, sizeof buf) == 0);
    // A plain copy must drop the older HTML.
    CHECK(blood_ui_clipboard_write_html(1, BYTES("plain"), NULL, 0) && fb_desktop_paste(1, &kind, 1) == 0);
    // Malformed offsets from another program.
    CHECK(OpenClipboard(window) && EmptyClipboard());
    static const char bad[] = "Version:0.9\r\nStartFragment:00000010\r\nEndFragment:99999999\r\n<p>x</p>";
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof bad);
    memcpy(GlobalLock(h), bad, sizeof bad);
    GlobalUnlock(h);
    SetClipboardData(RegisterClipboardFormatW(L"HTML Format"), h);
    CloseClipboard();
    CHECK(fb_desktop_paste(1, &kind, 1) == 0);
}

static void test_images(void) {
    struct { BITMAPINFOHEADER head; uint8_t px[4 * 2 * 3]; } dib = { .head = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = 2, .biHeight = 3, .biPlanes = 1, .biBitCount = 32 } };
    for (int i = 0; i < 6; i++) memcpy(dib.px + i * 4, (uint8_t[]){ 10, 20, 200, 0 }, 4);
    size_t size = 0;
    uint8_t *png = fb_png_from_dib((uint8_t *)&dib, sizeof dib, &size);
    CHECK(png && fb_picture_validate(png, size) == 1);
    CHECK(!fb_png_from_dib((uint8_t *)&dib, 20, &size));
    if (!png) return;
    uint64_t kind = 9, job = fb_picture_start(png, size, 0, 1 << 20), info[4] = { 0 };
    for (int i = 0; job && i < 500 && !fb_picture_poll(job, 0, info, 4); i++) Sleep(10);
    uint8_t rgba[24] = { 0 };
    CHECK(info[0] == 2 && info[1] == 3 && info[2] == size && info[3] == 0);
    if (job) fb_picture_take(job, rgba, sizeof rgba);
    CHECK(rgba[0] == 200 && rgba[1] == 20 && rgba[2] == 10 && rgba[3] == 255);
    CHECK(fb_desktop_copy_png(1, png, size));
    uint64_t n = fb_desktop_paste(1, &kind, 1);
    CHECK(kind == 0 && n == size);
    uint8_t *copy = malloc(n + 1);
    CHECK(fb_desktop_take_paste(copy, n) == n && !memcmp(copy, png, n));
    free(copy);
    free(png);
    CHECK(fb_picture_validate(BYTES("<svg xmlns='http://www.w3.org/2000/svg' width='9' height='9'/>")) == 0);
    CHECK(fb_picture_validate(BYTES("GIF89a broken file")) == 0);
}

static void test_figure(void) {
    static const char svg[] = "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='50' viewBox='0 0 100 50'>"
        "<rect x='0' y='0' width='50' height='50' fill='#ff0000'/><g transform='translate(50 0)'>"
        "<text x='25' y='40' text-anchor='middle' font-size='40' fill='#0000ff'>&#39;M&amp;</text></g></svg>";
    uint64_t job = fb_picture_start(BYTES(svg), 2, 1 << 20), info[4] = { 0 };
    for (int i = 0; job && i < 1000 && !fb_picture_poll(job, 0, info, 4); i++) Sleep(10);
    CHECK(info[0] == 200 && info[1] == 100);
    uint8_t *px = malloc(200 * 100 * 4);
    if (job) fb_picture_take(job, px, 200 * 100 * 4);
    const uint8_t *red = px + (50 * 200 + 20) * 4;
    CHECK(red[0] == 255 && red[2] == 0 && red[3] == 255);
    int blue = 0;
    for (int i = 0; i < 200 * 100; i++) if (px[i * 4 + 2] > 200 && px[i * 4] < 50 && px[i * 4 + 3] > 200) blue++;
    CHECK(blue > 100);
    free(px);
}

static void send_drop(const wchar_t *files, size_t chars) {
    HGLOBAL h = GlobalAlloc(GHND, sizeof(DROPFILES) + chars * sizeof *files);
    DROPFILES *d = GlobalLock(h);
    d->pFiles = sizeof *d;
    d->fWide = TRUE;
    memcpy(d + 1, files, chars * sizeof *files);
    GlobalUnlock(h);
    SendMessageW(window, WM_DROPFILES, (WPARAM)h, 0);
}

static void test_drop(void) {
    uint8_t buf[512] = { 0 };
    fb_desktop_frame(1, 0, 0, 0);
    static const wchar_t files[] = L"C:\\Notes\\\u00c9 #1.md\0C:\\b%.md\0";
    send_drop(files, sizeof files / sizeof *files);
    uint64_t n = fb_desktop_drop(NULL, 0);
    CHECK(n < sizeof buf && fb_desktop_drop(buf, sizeof buf) == n);
    CHECK(!strcmp((char *)buf, "file:///C:/Notes/%C3%89%20%231.md\r\nfile:///C:/b%25.md\r\n"));
    CHECK(fb_desktop_drop(buf, sizeof buf) == 0);
}

static DWORD WINAPI answer(void *arg) {
    uint64_t id = (uintptr_t)arg, size = 0, serial = 0;
    for (int i = 0; i < 500 && !(serial = fb_desktop_pipe_pending(id, &size, 1)); i++) Sleep(10);
    uint8_t *data = malloc(size + 1);
    if (fb_desktop_pipe_take(id, serial, data, size) == size && size == 3000000 && data[0] == 'x' && data[size - 1] == 'x')
        fb_desktop_pipe_reply(id, serial, BYTES("opened"));
    free(data);
    return 0;
}

static void test_pipe(void) {
    char name[64];
    snprintf(name, sizeof name, "fullbleed-native-test-%lu", GetCurrentProcessId());
    uint64_t id = fb_desktop_pipe_open(BYTES(name));
    CHECK(id && !fb_desktop_pipe_open(BYTES(name)) && !fb_desktop_pipe_open(BYTES("..\\x")));
    char *big = malloc(3000000);
    memset(big, 'x', 3000000);
    for (int i = 0; i < 3; i++) {
        HANDLE thread = CreateThread(NULL, 0, answer, (void *)(uintptr_t)id, 0, NULL);
        uint8_t buf[16] = { 0 };
        CHECK(fb_desktop_pipe_call(BYTES(name), (uint8_t *)big, 3000000) == 3);
        CHECK(fb_desktop_pipe_answer(buf, sizeof buf) == 6 && !memcmp(buf, "opened", 6));
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    free(big);
    fb_desktop_pipe_close(id);
    CHECK(fb_desktop_pipe_call(BYTES(name), BYTES("{}")) == 0);
}

int main(void) {
    HWINSTA station = CreateWindowStationW(NULL, 0, GENERIC_ALL, NULL);
    if (!station || !SetProcessWindowStation(station)) { printf("No window station: %lu\n", GetLastError()); return 2; }
    HDESK desktop = CreateDesktopW(L"fullbleed-test", NULL, NULL, 0, GENERIC_ALL, NULL);
    if (!desktop || !SetThreadDesktop(desktop)) { printf("No desktop: %lu\n", GetLastError()); return 2; }
    window = CreateWindowExW(0, L"STATIC", L"test", WS_OVERLAPPED, 0, 0, 100, 100, NULL, NULL, NULL, NULL);
    CHECK(window != NULL);
    test_clipboard();
    test_images();
    test_figure();
    test_drop();
    test_pipe();
    CHECK(!fb_desktop_open(BYTES("file:///C:/Windows/notepad.exe")) && !fb_desktop_open(BYTES("ms-settings:about")));
    printf(failures ? "%d failed\n" : "native services ok\n", failures);
    return failures != 0;
}
