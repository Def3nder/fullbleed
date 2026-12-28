// Local agent and single-window requests over named pipes. The pipe admits
// this Windows account only, rejects remote clients and carries one framed
// request at a time. A worker does the blocking I/O and Blood checks access.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sddl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define PIPE_LIMIT (32u * 1024u * 1024u)
#define REQUEST_LIMIT (4u * 1024u * 1024u)
#define REPLY_MS 8000
#define READ_MS 3000

typedef struct {
    HANDLE pipe, thread, stop, replied;
    CRITICAL_SECTION lock;
    uint8_t *input, *output;
    uint32_t input_size, output_size;
    int32_t serial;
    bool pending;
} Listener;

static Listener *listeners[4];

static wchar_t *user_sid(HANDLE process) {
    HANDLE token;
    wchar_t *text = NULL;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return NULL;
    union { TOKEN_USER user; uint8_t space[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)]; } info;
    DWORD size;
    if (GetTokenInformation(token, TokenUser, &info, sizeof info, &size)) ConvertSidToStringSidW(info.user.User.Sid, &text);
    CloseHandle(token);
    return text;
}

static bool pipe_name(const uint8_t *name, uint64_t len, const wchar_t *sid, wchar_t out[256]) {
    if (!len || len > 80) return false;
    char part[81];
    for (uint64_t i = 0; i < len; i++) {
        char c = (char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
        part[i] = c;
    }
    part[len] = 0;
    return swprintf(out, 256, L"\\\\.\\pipe\\%hs-%ls", part, sid) > 0;
}

// Overlapped transfer with a deadline and an optional stop event.
static bool transfer(HANDLE pipe, HANDLE stop, void *data, uint32_t size, bool write, DWORD ms) {
    uint8_t *p = data;
    ULONGLONG end = GetTickCount64() + ms;
    OVERLAPPED io = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
    if (!io.hEvent) return false;
    HANDLE waits[] = { io.hEvent, stop };
    while (size) {
        DWORD n = 0, chunk = size > 65536 ? 65536 : size;
        ULONGLONG now = GetTickCount64();
        ResetEvent(io.hEvent);
        BOOL ok = write ? WriteFile(pipe, p, chunk, NULL, &io) : ReadFile(pipe, p, chunk, NULL, &io);
        if (!ok && GetLastError() != ERROR_IO_PENDING) break;
        if (!ok && (now >= end || WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, (DWORD)(end - now)) != WAIT_OBJECT_0)) {
            CancelIoEx(pipe, &io);
            GetOverlappedResult(pipe, &io, &n, TRUE);
            break;
        }
        if (!GetOverlappedResult(pipe, &io, &n, TRUE) || !n) break;
        p += n;
        size -= n;
    }
    CloseHandle(io.hEvent);
    return size == 0;
}

static uint8_t *receive(HANDLE pipe, HANDLE stop, uint32_t limit, DWORD ms, uint32_t *size) {
    uint32_t n = 0;
    if (!transfer(pipe, stop, &n, sizeof n, false, ms) || !n || n > limit) return NULL;
    uint8_t *data = malloc(n);
    if (data && transfer(pipe, stop, data, n, false, ms)) { *size = n; return data; }
    free(data);
    return NULL;
}

static bool deliver(HANDLE pipe, HANDLE stop, const uint8_t *data, uint32_t size, DWORD ms) {
    return transfer(pipe, stop, &size, sizeof size, true, ms) && transfer(pipe, stop, (void *)data, size, true, ms);
}

static void clear(Listener *l) {
    free(l->input);
    free(l->output);
    l->input = l->output = NULL;
    l->input_size = l->output_size = 0;
    l->pending = false;
}

static DWORD WINAPI serve(void *arg) {
    Listener *l = arg;
    OVERLAPPED io = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
    HANDLE waits[] = { io.hEvent, l->stop }, reply[] = { l->replied, l->stop };
    while (io.hEvent && WaitForSingleObject(l->stop, 0) == WAIT_TIMEOUT) {
        ResetEvent(io.hEvent);
        if (!ConnectNamedPipe(l->pipe, &io)) {
            DWORD error = GetLastError(), n;
            if (error == ERROR_IO_PENDING) {
                if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
                    CancelIoEx(l->pipe, &io);
                    GetOverlappedResult(l->pipe, &io, &n, TRUE);
                    break;
                }
            } else if (error != ERROR_PIPE_CONNECTED) {
                DisconnectNamedPipe(l->pipe);
                if (WaitForSingleObject(l->stop, 50) != WAIT_TIMEOUT) break;
                continue;
            }
        }
        uint32_t size = 0;
        uint8_t *data = receive(l->pipe, l->stop, REQUEST_LIMIT, READ_MS, &size);
        if (data) {
            EnterCriticalSection(&l->lock);
            clear(l);
            ResetEvent(l->replied);
            l->input = data;
            l->input_size = size;
            l->serial = l->serial == INT32_MAX ? 1 : l->serial + 1;
            l->pending = true;
            LeaveCriticalSection(&l->lock);
            WaitForMultipleObjects(2, reply, FALSE, REPLY_MS);
            // Expire the request under the lock. A late reply is discarded.
            EnterCriticalSection(&l->lock);
            uint8_t *output = l->output;
            uint32_t length = l->output_size;
            l->output = NULL;
            clear(l);
            l->serial = l->serial == INT32_MAX ? 1 : l->serial + 1;
            LeaveCriticalSection(&l->lock);
            static const char late[] = "{\"error\":\"Timed out. Read the document again before retrying.\"}";
            if (output ? deliver(l->pipe, l->stop, output, length, READ_MS) :
                deliver(l->pipe, l->stop, (const uint8_t *)late, sizeof late - 1, READ_MS)) {
                // The client closes after reading. Disconnecting first drops data.
                uint8_t end;
                transfer(l->pipe, l->stop, &end, 1, false, READ_MS);
            }
            free(output);
        }
        DisconnectNamedPipe(l->pipe);
    }
    if (io.hEvent) CloseHandle(io.hEvent);
    return 0;
}

static void destroy(Listener *l) {
    if (l->stop) SetEvent(l->stop);
    if (l->thread) { WaitForSingleObject(l->thread, INFINITE); CloseHandle(l->thread); }
    if (l->pipe && l->pipe != INVALID_HANDLE_VALUE) CloseHandle(l->pipe);
    if (l->stop) CloseHandle(l->stop);
    if (l->replied) CloseHandle(l->replied);
    clear(l);
    DeleteCriticalSection(&l->lock);
    free(l);
}

// Return the listener's slot plus one, or zero when another instance owns it.
uint64_t fb_desktop_pipe_open(const uint8_t *name, uint64_t len) {
    int slot = 0;
    while (slot < 4 && listeners[slot]) slot++;
    wchar_t *sid = slot < 4 ? user_sid(GetCurrentProcess()) : NULL, path[256], rules[256];
    PSECURITY_DESCRIPTOR security = NULL;
    Listener *l = NULL;
    if (sid && pipe_name(name, len, sid, path)) {
        // Owner only, with no inherited entries. Keep lower-integrity processes out.
        swprintf(rules, 256, L"O:%lsD:P(A;;GA;;;%ls)S:(ML;;NWNR;;;ME)", sid, sid);
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(rules, SDDL_REVISION_1, &security, NULL) &&
            (l = calloc(1, sizeof *l))) {
            InitializeCriticalSection(&l->lock);
            SECURITY_ATTRIBUTES attributes = { sizeof attributes, security, FALSE };
            l->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
            l->replied = CreateEventW(NULL, TRUE, FALSE, NULL);
            l->pipe = CreateNamedPipeW(path, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &attributes);
            if (l->stop && l->replied && l->pipe != INVALID_HANDLE_VALUE) l->thread = CreateThread(NULL, 0, serve, l, 0, NULL);
            if (l->thread) listeners[slot] = l;
            else { destroy(l); l = NULL; }
        }
    }
    if (security) LocalFree(security);
    if (sid) LocalFree(sid);
    return l ? (uint64_t)slot + 1 : 0;
}

static Listener *find(uint64_t id) { return id && id <= 4 ? listeners[id - 1] : NULL; }

void fb_desktop_pipe_close(uint64_t id) {
    Listener *l = find(id);
    if (!l) return;
    listeners[id - 1] = NULL;
    destroy(l);
}

// Report the waiting request's serial and size, without consuming it.
uint64_t fb_desktop_pipe_pending(uint64_t id, uint64_t *size, uint64_t count) {
    Listener *l = find(id);
    uint64_t serial = 0;
    if (!l || !count) return 0;
    EnterCriticalSection(&l->lock);
    if (l->pending) { serial = (uint64_t)l->serial; size[0] = l->input_size; }
    LeaveCriticalSection(&l->lock);
    return serial;
}

uint64_t fb_desktop_pipe_take(uint64_t id, uint64_t serial, uint8_t *out, uint64_t cap) {
    Listener *l = find(id);
    uint64_t n = 0;
    if (!l) return 0;
    EnterCriticalSection(&l->lock);
    if (l->pending && (uint64_t)l->serial == serial && cap == l->input_size) {
        memcpy(out, l->input, cap);
        l->pending = false;
        n = cap;
    }
    LeaveCriticalSection(&l->lock);
    return n;
}

uint64_t fb_desktop_pipe_alive(uint64_t id, uint64_t serial) {
    Listener *l = find(id);
    if (!l) return 0;
    EnterCriticalSection(&l->lock);
    bool alive = (uint64_t)l->serial == serial && l->input;
    LeaveCriticalSection(&l->lock);
    return alive;
}

uint64_t fb_desktop_pipe_reply(uint64_t id, uint64_t serial, const uint8_t *data, uint64_t len) {
    Listener *l = find(id);
    bool ok = false;
    if (!l || !len || len > PIPE_LIMIT) return 0;
    EnterCriticalSection(&l->lock);
    if ((uint64_t)l->serial == serial && l->input && !l->output && (l->output = malloc(len))) {
        memcpy(l->output, data, len);
        l->output_size = (uint32_t)len;
        ok = SetEvent(l->replied);
    }
    LeaveCriticalSection(&l->lock);
    return ok;
}

// The caller's side. Verify who serves the pipe before sending any text.
static uint8_t *answer;
static uint32_t answer_size;

// 0 is unavailable, 1 an untrusted server, 2 no reply and 3 a stored reply.
uint64_t fb_desktop_pipe_call(const uint8_t *name, uint64_t len, const uint8_t *data, uint64_t size) {
    free(answer);
    answer = NULL;
    answer_size = 0;
    if (!size || size > REQUEST_LIMIT) return 0;
    wchar_t *sid = user_sid(GetCurrentProcess()), path[256];
    HANDLE pipe = INVALID_HANDLE_VALUE;
    if (sid && pipe_name(name, len, sid, path)) {
        ULONGLONG end = GetTickCount64() + 2000;
        for (;;) {
            pipe = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
            if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY || GetTickCount64() >= end) break;
            WaitNamedPipeW(path, 200);
        }
    }
    uint64_t result = 0;
    if (pipe != INVALID_HANDLE_VALUE) {
        ULONG pid = 0;
        HANDLE process = GetNamedPipeServerProcessId(pipe, &pid) ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : NULL;
        wchar_t *owner = process ? user_sid(process) : NULL;
        result = owner && !wcscmp(owner, sid) ? 2 : 1;
        if (owner) LocalFree(owner);
        if (process) CloseHandle(process);
        if (result == 2) {
            AllowSetForegroundWindow(pid);
            if (deliver(pipe, NULL, data, (uint32_t)size, 10000) &&
                (answer = receive(pipe, NULL, PIPE_LIMIT, 10000, &answer_size))) result = 3;
        }
        CloseHandle(pipe);
    }
    if (sid) LocalFree(sid);
    return result;
}

uint64_t fb_desktop_pipe_answer(uint8_t *out, uint64_t cap) {
    uint64_t n = answer_size;
    if (n && cap >= n) {
        memcpy(out, answer, n);
        free(answer);
        answer = NULL;
        answer_size = 0;
    }
    return n;
}
