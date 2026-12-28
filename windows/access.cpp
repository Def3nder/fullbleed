// Publish the open document to screen readers through UI Automation. pkg/ui
// describes the buttons and fields. This adds one text element beside them,
// with its caret, selection, lines and on-screen positions.
//
// Clients call in on their own threads. Everything they read is behind one
// lock, and a request to select text waits for the editor's next update.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <ole2.h>
#include <uiautomation.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern "C" void *ui_win_hwnd_for_host(uint64_t host);
extern "C" void *ui_win_a11y_root_for_host(uint64_t host);
extern "C" float blood_ui_ui_scale(uint64_t host);
extern "C" IRawElementProviderFragment *fb_access_first_node(IRawElementProviderFragment *root);

// Offsets are UTF-16 units here and UTF-8 bytes in Blood.
struct Span { int start, end; float x, y, w, h; };
struct Box { float x, y, w, h; };

static struct {
    SRWLOCK lock;
    HWND hwnd;
    float scale;
    wchar_t *text;
    int length;
    uint32_t *ascii;    // Bytes before each block of 256 units.
    int *rows, *paragraphs;
    int row_count, paragraph_count;
    Span *spans;
    int span_count;
    Box box;
    wchar_t title[300];
    uint64_t tab, rev, stamp;
    int anchor, caret;
    bool writing, focused, pending;
    int from, to;
} doc = { SRWLOCK_INIT };

struct Read {
    Read() { AcquireSRWLockShared(&doc.lock); }
    ~Read() { ReleaseSRWLockShared(&doc.lock); }
};
struct Write {
    Write() { AcquireSRWLockExclusive(&doc.lock); }
    ~Write() { ReleaseSRWLockExclusive(&doc.lock); }
};

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---------------------------------------------------------------------------
// Offsets
static int utf8_size(const wchar_t *s, int i) {
    wchar_t c = s[i];
    if (c < 0x80) return 1;
    if (c < 0x800) return 2;
    return c >= 0xd800 && c < 0xe000 ? 2 : 3; // Each half of a pair counts two.
}

static int to_units(uint64_t byte) {
    int lo = 0, hi = doc.length / 256 + 1;
    while (doc.ascii && lo + 1 < hi) {
        int mid = (lo + hi) / 2;
        if (doc.ascii[mid] <= byte) lo = mid;
        else hi = mid;
    }
    uint64_t at = doc.ascii ? doc.ascii[lo] : 0;
    int i = lo * 256;
    while (i < doc.length && at < byte) at += static_cast<uint64_t>(utf8_size(doc.text, i++));
    return i;
}

static uint64_t to_bytes(int unit) {
    if (!doc.ascii) return 0;
    int block = unit / 256;
    uint64_t at = doc.ascii[block];
    for (int i = block * 256; i < unit; i++) at += static_cast<uint64_t>(utf8_size(doc.text, i));
    return at;
}

static bool joins(int i) {
    wchar_t c = doc.text[i], before = doc.text[i - 1];
    if (c >= 0xdc00 && c < 0xe000 && before >= 0xd800 && before < 0xdc00) return true;
    if (c == 0x200d || before == 0x200d || (c >= 0xfe00 && c <= 0xfe0f)) return true;
    WORD type = 0;
    return c >= 0x300 && GetStringTypeW(CT_CTYPE3, &c, 1, &type) && (type & C3_NONSPACING);
}

enum { SPACE, WORD_CHAR, MARK, BREAK };
static int kind(int i) {
    wchar_t c = doc.text[i];
    if (c == L'\n') return BREAK;
    if (c == L' ' || c == L'\t' || c == 0xa0) return SPACE;
    if (c == L'_' || c >= 0xd800) return WORD_CHAR;
    return IsCharAlphaNumericW(c) || (c >= 0x300 && c < 0x370) ? WORD_CHAR : MARK;
}

// The largest index in a sorted list whose start is at or before pos.
static int find(const int *starts, int count, int pos) {
    int lo = 0, hi = count;
    while (lo + 1 < hi) {
        int mid = (lo + hi) / 2;
        if (starts[mid] <= pos) lo = mid;
        else hi = mid;
    }
    return lo;
}

// UI Automation asks providers to round unsupported units up.
static TextUnit supported(TextUnit unit) {
    if (unit == TextUnit_Format) return TextUnit_Word;
    if (unit == TextUnit_Page) return TextUnit_Document;
    return unit;
}

static const int *starts_of(TextUnit unit, int *count) {
    bool rows = unit == TextUnit_Line && doc.row_count;
    *count = rows ? doc.row_count : doc.paragraph_count;
    return rows ? doc.rows : doc.paragraphs;
}

static bool boundary(TextUnit unit, int i) {
    if (i <= 0 || i >= doc.length) return true;
    if (unit == TextUnit_Character) return !joins(i);
    if (unit == TextUnit_Word) {
        int a = kind(i - 1), b = kind(i);
        return a == BREAK || b == BREAK || (a != b && b != SPACE);
    }
    if (unit == TextUnit_Document) return false;
    int n;
    const int *starts = starts_of(unit, &n);
    return n && starts[find(starts, n, i)] == i;
}

static int after(TextUnit unit, int i) {
    if (i >= doc.length || unit == TextUnit_Document) return doc.length;
    if (unit == TextUnit_Line || unit == TextUnit_Paragraph) {
        int n;
        const int *starts = starts_of(unit, &n);
        int j = n ? find(starts, n, i) + 1 : 0;
        return n && j < n ? starts[j] : doc.length;
    }
    do i++; while (!boundary(unit, i));
    return i;
}

static int before(TextUnit unit, int i) {
    if (i <= 0 || unit == TextUnit_Document) return 0;
    if (unit == TextUnit_Line || unit == TextUnit_Paragraph) {
        int n;
        const int *starts = starts_of(unit, &n);
        if (!n) return 0;
        int j = find(starts, n, i);
        return starts[j] < i ? starts[j] : j ? starts[j - 1] : 0;
    }
    do i--; while (!boundary(unit, i));
    return i;
}

// The end of a document only starts a unit when its last line is empty.
static bool starts_unit(TextUnit unit, int i) {
    if (i < doc.length) return true;
    if (unit != TextUnit_Line && unit != TextUnit_Paragraph) return doc.length == 0;
    return doc.length == 0 || doc.text[doc.length - 1] == L'\n';
}

static int unit_start(TextUnit unit, int i) {
    if (i >= doc.length && !starts_unit(unit, i)) return before(unit, doc.length);
    return boundary(unit, i) && (unit != TextUnit_Document || i <= 0) ? i : before(unit, i);
}

// ---------------------------------------------------------------------------
// Positions
static bool to_screen(float x, float y, POINT *p) {
    p->x = static_cast<LONG>(x * doc.scale + 0.5f);
    p->y = static_cast<LONG>(y * doc.scale + 0.5f);
    return doc.hwnd && ClientToScreen(doc.hwnd, p);
}

// A row's characters share its width. That is exact in Source and close in Visual.
static float inside(const Span &s, int i) {
    return s.end > s.start ? s.x + s.w * static_cast<float>(clamp(i, s.start, s.end) - s.start) / static_cast<float>(s.end - s.start) : s.x;
}

static UiaRect editor_rect() {
    POINT a, b;
    if (!to_screen(doc.box.x, doc.box.y, &a) || !to_screen(doc.box.x + doc.box.w, doc.box.y + doc.box.h, &b)) return {};
    return { static_cast<double>(a.x), static_cast<double>(a.y), static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y) };
}

// ---------------------------------------------------------------------------
class Editor;

static HRESULT text_value(const wchar_t *s, int n, BSTR *out) {
    *out = SysAllocStringLen(s ? s : L"", static_cast<UINT>(n));
    return *out ? S_OK : E_OUTOFMEMORY;
}

class Range : public ITextRangeProvider {
    LONG refs = 1;
    Editor *owner;
    uint64_t tab;
    int start, end;
    // Edits can shorten the document under a range that a client still holds.
    bool live() {
        if (tab != doc.tab || !doc.tab) return false;
        start = clamp(start, 0, doc.length);
        end = clamp(end, start, doc.length);
        return true;
    }
    static Range *peer(ITextRangeProvider *p);
public:
    Range(Editor *editor, uint64_t id, int from, int to);
    virtual ~Range();
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = static_cast<ULONG>(InterlockedDecrement(&refs));
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (!out) return E_POINTER;
        *out = id == __uuidof(IUnknown) || id == __uuidof(ITextRangeProvider) ? this : nullptr;
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(ITextRangeProvider **out) override {
        if (!out) return E_POINTER;
        Read hold;
        *out = new Range(owner, tab, start, end);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Compare(ITextRangeProvider *other, BOOL *out) override {
        if (!other || !out) return E_POINTER;
        Range *r = peer(other);
        *out = r->tab == tab && r->start == start && r->end == end;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CompareEndpoints(TextPatternRangeEndpoint mine, ITextRangeProvider *other, TextPatternRangeEndpoint theirs, int *out) override {
        if (!other || !out) return E_POINTER;
        Range *r = peer(other);
        *out = (mine == TextPatternRangeEndpoint_Start ? start : end) - (theirs == TextPatternRangeEndpoint_Start ? r->start : r->end);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ExpandToEnclosingUnit(TextUnit wanted) override {
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        TextUnit unit = supported(wanted);
        if (unit == TextUnit_Character && start == doc.length) { end = start; return S_OK; }
        start = unit_start(unit, start);
        end = after(unit, start);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindAttribute(TEXTATTRIBUTEID, VARIANT, BOOL, ITextRangeProvider **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindText(BSTR text, BOOL backward, BOOL fold, ITextRangeProvider **out) override {
        if (!text || !out) return E_POINTER;
        *out = nullptr;
        int size = static_cast<int>(SysStringLen(text));
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!size) return E_INVALIDARG;
        int at = end > start ? FindStringOrdinal(backward ? FIND_FROMEND : FIND_FROMSTART, doc.text + start, end - start, text, size, fold) : -1;
        if (at >= 0) *out = new Range(owner, tab, start + at, start + at + size);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAttributeValue(TEXTATTRIBUTEID id, VARIANT *out) override {
        if (!out) return E_POINTER;
        VariantInit(out);
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (id == UIA_IsReadOnlyAttributeId || id == UIA_IsHiddenAttributeId || id == UIA_IsActiveAttributeId) {
            bool on = id == UIA_IsReadOnlyAttributeId ? !doc.writing : id == UIA_IsActiveAttributeId && doc.focused;
            out->vt = VT_BOOL;
            out->boolVal = on ? VARIANT_TRUE : VARIANT_FALSE;
            return S_OK;
        }
        out->vt = VT_UNKNOWN;
        return UiaGetReservedNotSupportedValue(&out->punkVal);
    }
    HRESULT STDMETHODCALLTYPE GetBoundingRectangles(SAFEARRAY **out) override {
        if (!out) return E_POINTER;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        double *rects = static_cast<double *>(malloc(sizeof(double) * 4 * static_cast<size_t>(doc.span_count + 1)));
        if (!rects) return E_OUTOFMEMORY;
        LONG n = 0;
        for (int i = 0; i < doc.span_count; i++) {
            const Span &s = doc.spans[i];
            // Keep an empty line locatable for readers that highlight it.
            bool blank = s.start == s.end && start <= s.start && end > s.start;
            if (!blank && (s.end <= start || s.start >= end)) continue;
            float left = inside(s, start), right = blank ? s.x + 4 : inside(s, end);
            POINT a, b;
            if (!to_screen(left, s.y, &a) || !to_screen(right, s.y + s.h, &b)) continue;
            rects[n++] = a.x;
            rects[n++] = a.y;
            rects[n++] = b.x - a.x;
            rects[n++] = b.y - a.y;
        }
        *out = SafeArrayCreateVector(VT_R8, 0, static_cast<ULONG>(n));
        void *data;
        if (*out && n && SUCCEEDED(SafeArrayAccessData(*out, &data))) {
            memcpy(data, rects, sizeof(double) * static_cast<size_t>(n));
            SafeArrayUnaccessData(*out);
        }
        free(rects);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE GetEnclosingElement(IRawElementProviderSimple **out) override;
    HRESULT STDMETHODCALLTYPE GetText(int limit, BSTR *out) override {
        if (!out) return E_POINTER;
        if (limit < -1) return E_INVALIDARG;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        int n = end - start;
        if (limit >= 0 && n > limit) n = limit;
        return text_value(doc.text + start, n, out);
    }
    HRESULT STDMETHODCALLTYPE Move(TextUnit wanted, int count, int *out) override {
        if (!out) return E_POINTER;
        *out = 0;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        TextUnit unit = supported(wanted);
        bool empty = start == end;
        int at = empty ? start : unit_start(unit, start), moved = 0;
        while (moved < count) {
            int next = after(unit, at);
            if (next == at || (!empty && !starts_unit(unit, next))) break;
            at = next;
            moved++;
        }
        while (moved > count && at > 0) { at = before(unit, at); moved--; }
        if (moved) {
            start = at;
            end = empty ? at : after(unit, at);
        }
        *out = moved;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE MoveEndpointByUnit(TextPatternRangeEndpoint which, TextUnit wanted, int count, int *out) override {
        if (!out) return E_POINTER;
        *out = 0;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        TextUnit unit = supported(wanted);
        int at = which == TextPatternRangeEndpoint_Start ? start : end, moved = 0;
        while (moved < count && at < doc.length) { at = after(unit, at); moved++; }
        while (moved > count && at > 0) { at = before(unit, at); moved--; }
        place(which, at);
        *out = moved;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE MoveEndpointByRange(TextPatternRangeEndpoint which, ITextRangeProvider *other, TextPatternRangeEndpoint theirs) override {
        if (!other) return E_POINTER;
        Range *r = peer(other);
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        place(which, clamp(theirs == TextPatternRangeEndpoint_Start ? r->start : r->end, 0, doc.length));
        return S_OK;
    }
    void place(TextPatternRangeEndpoint which, int at) {
        if (which == TextPatternRangeEndpoint_Start) { start = at; if (end < at) end = at; }
        else { end = at; if (start > at) start = at; }
    }
    HRESULT STDMETHODCALLTYPE Select() override {
        Write hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!doc.writing) return UIA_E_INVALIDOPERATION;
        doc.from = start;
        doc.to = end;
        doc.pending = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE AddToSelection() override { return UIA_E_INVALIDOPERATION; }
    HRESULT STDMETHODCALLTYPE RemoveFromSelection() override { return UIA_E_INVALIDOPERATION; }
    // The editor reveals the caret itself when a selection moves it.
    HRESULT STDMETHODCALLTYPE ScrollIntoView(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetChildren(SAFEARRAY **out) override {
        if (!out) return E_POINTER;
        *out = SafeArrayCreateVector(VT_UNKNOWN, 0, 0);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
};

class Editor : public IRawElementProviderSimple, public IRawElementProviderFragment, public ITextProvider2 {
    LONG refs = 1;
    HWND hwnd;
    IRawElementProviderFragment *root;
    bool live() const { return doc.tab && doc.hwnd == hwnd; }
    HRESULT range(int from, int to, ITextRangeProvider **out) {
        *out = new Range(this, doc.tab, from, to);
        return S_OK;
    }
    HRESULT list(int from, int to, SAFEARRAY **out) {
        *out = SafeArrayCreateVector(VT_UNKNOWN, 0, 1);
        if (!*out) return E_OUTOFMEMORY;
        ITextRangeProvider *r;
        range(from, to, &r);
        LONG i = 0;
        HRESULT hr = SafeArrayPutElement(*out, &i, static_cast<IUnknown *>(r));
        r->Release();
        return hr;
    }
public:
    Editor(HWND window, IRawElementProviderFragment *parent) : hwnd(window), root(parent) { root->AddRef(); }
    virtual ~Editor() { root->Release(); }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = static_cast<ULONG>(InterlockedDecrement(&refs));
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple)) *out = static_cast<IRawElementProviderSimple *>(this);
        else if (id == __uuidof(IRawElementProviderFragment)) *out = static_cast<IRawElementProviderFragment *>(this);
        else if (id == __uuidof(ITextProvider) || id == __uuidof(ITextProvider2)) *out = static_cast<ITextProvider2 *>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions *out) override {
        if (!out) return E_POINTER;
        *out = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID id, IUnknown **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == UIA_TextPatternId || id == UIA_TextPattern2Id) {
            *out = static_cast<ITextProvider2 *>(this);
            AddRef();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT *out) override {
        if (!out) return E_POINTER;
        VariantInit(out);
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        const wchar_t *text = nullptr;
        int flag = -1;
        switch (id) {
            case UIA_ControlTypePropertyId:
                out->vt = VT_I4;
                out->lVal = doc.writing ? UIA_EditControlTypeId : UIA_DocumentControlTypeId;
                return S_OK;
            case UIA_NamePropertyId: text = doc.title; break;
            case UIA_AutomationIdPropertyId: text = L"document"; break;
            case UIA_ClassNamePropertyId: text = L"FullBleedEditor"; break;
            case UIA_FrameworkIdPropertyId: text = L"FullBleed"; break;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
            case UIA_IsEnabledPropertyId:
            case UIA_IsKeyboardFocusablePropertyId: flag = 1; break;
            case UIA_HasKeyboardFocusPropertyId: flag = doc.focused; break;
            case UIA_IsOffscreenPropertyId: flag = doc.box.w <= 0; break;
            case UIA_IsPasswordPropertyId: flag = 0; break;
            default: return S_OK;
        }
        if (text) {
            out->vt = VT_BSTR;
            return text_value(text, static_cast<int>(wcslen(text)), &out->bstrVal);
        }
        out->vt = VT_BOOL;
        out->boolVal = flag ? VARIANT_TRUE : VARIANT_FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection way, IRawElementProviderFragment **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (way == NavigateDirection_Parent) { root->AddRef(); *out = root; }
        if (way == NavigateDirection_NextSibling) *out = fb_access_first_node(root);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY **out) override {
        if (!out) return E_POINTER;
        *out = SafeArrayCreateVector(VT_I4, 0, 2);
        if (!*out) return E_OUTOFMEMORY;
        int id[] = { UiaAppendRuntimeId, 0x4642 };
        for (LONG i = 0; i < 2; i++) SafeArrayPutElement(*out, &i, &id[i]);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect *out) override {
        if (!out) return E_POINTER;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = editor_rect();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFocus() override {
        Write hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (doc.writing && !doc.pending) {
            // Accepting the current selection also returns focus to the editor.
            doc.from = doc.anchor;
            doc.to = doc.caret;
            doc.pending = true;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot **out) override {
        return out ? root->QueryInterface(IID_PPV_ARGS(out)) : E_POINTER;
    }

    HRESULT STDMETHODCALLTYPE GetSelection(SAFEARRAY **out) override {
        if (!out) return E_POINTER;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        return doc.anchor < doc.caret ? list(doc.anchor, doc.caret, out) : list(doc.caret, doc.anchor, out);
    }
    HRESULT STDMETHODCALLTYPE GetVisibleRanges(SAFEARRAY **out) override {
        if (!out) return E_POINTER;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!doc.span_count) return list(0, doc.length, out);
        return list(doc.spans[0].start, doc.spans[doc.span_count - 1].end, out);
    }
    HRESULT STDMETHODCALLTYPE RangeFromChild(IRawElementProviderSimple *, ITextRangeProvider **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE RangeFromPoint(UiaPoint point, ITextRangeProvider **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        POINT p = { static_cast<LONG>(point.x), static_cast<LONG>(point.y) };
        ScreenToClient(hwnd, &p);
        float x = static_cast<float>(p.x) / doc.scale, y = static_cast<float>(p.y) / doc.scale, best = 1e30f;
        int at = 0;
        for (int i = 0; i < doc.span_count; i++) {
            const Span &s = doc.spans[i];
            float dy = y < s.y ? s.y - y : y >= s.y + s.h ? y - s.y - s.h + 1 : 0;
            float dx = x < s.x ? s.x - x : x > s.x + s.w ? x - s.x - s.w : 0;
            if (dy * 10000 + dx >= best) continue;
            best = dy * 10000 + dx;
            float part = s.w > 0 ? (x - s.x) / s.w : 0;
            at = clamp(s.start + static_cast<int>(part * static_cast<float>(s.end - s.start)), s.start, s.end);
        }
        while (at > 0 && at < doc.length && joins(at)) at--;
        return range(at, at, out);
    }
    HRESULT STDMETHODCALLTYPE get_DocumentRange(ITextRangeProvider **out) override {
        if (!out) return E_POINTER;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        return range(0, doc.length, out);
    }
    HRESULT STDMETHODCALLTYPE get_SupportedTextSelection(SupportedTextSelection *out) override {
        if (!out) return E_POINTER;
        *out = SupportedTextSelection_Single;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RangeFromAnnotation(IRawElementProviderSimple *, ITextRangeProvider **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE GetCaretRange(BOOL *active, ITextRangeProvider **out) override {
        if (!active || !out) return E_POINTER;
        Read hold;
        if (!live()) return UIA_E_ELEMENTNOTAVAILABLE;
        *active = doc.focused;
        return range(doc.caret, doc.caret, out);
    }
};

Range::Range(Editor *editor, uint64_t id, int from, int to) : owner(editor), tab(id), start(from), end(to) { owner->AddRef(); }
Range::~Range() { owner->Release(); }
// UI Automation only pairs ranges from the same provider.
Range *Range::peer(ITextRangeProvider *p) { return static_cast<Range *>(p); }
HRESULT Range::GetEnclosingElement(IRawElementProviderSimple **out) {
    return out ? owner->QueryInterface(IID_PPV_ARGS(out)) : E_POINTER;
}

// ---------------------------------------------------------------------------
// Called by pkg/ui's window provider, see host.patch.
extern "C" IRawElementProviderFragment *fb_access_editor(HWND hwnd, IRawElementProviderFragment *root) {
    {
        Read hold;
        if (!hwnd || !doc.tab || doc.hwnd != hwnd) return nullptr;
    }
    return static_cast<IRawElementProviderFragment *>(new Editor(hwnd, root));
}

extern "C" bool fb_access_focused(HWND hwnd) {
    Read hold;
    return hwnd && doc.tab && doc.hwnd == hwnd && doc.focused;
}

// The editor's area in square points when it is under this screen position.
extern "C" double fb_access_hit(HWND hwnd, double x, double y) {
    Read hold;
    if (!hwnd || !doc.tab || doc.hwnd != hwnd) return 0;
    UiaRect r = editor_rect();
    bool inside = x >= r.left && x < r.left + r.width && y >= r.top && y < r.top + r.height;
    return inside ? static_cast<double>(doc.box.w) * doc.box.h : 0;
}

// ---------------------------------------------------------------------------
// Called by Blood on the UI thread.
static uint64_t current_host;

static void raise(const EVENTID *events, int count, bool renamed) {
    void *found = count || renamed ? ui_win_a11y_root_for_host(current_host) : nullptr;
    if (!found) return;
    IRawElementProviderSimple *window = static_cast<IRawElementProviderSimple *>(found);
    IRawElementProviderFragment *root = nullptr;
    if (SUCCEEDED(window->QueryInterface(IID_PPV_ARGS(&root)))) {
        if (IRawElementProviderFragment *fragment = fb_access_editor(static_cast<HWND>(ui_win_hwnd_for_host(current_host)), root)) {
            IRawElementProviderSimple *editor = nullptr;
            fragment->QueryInterface(IID_PPV_ARGS(&editor));
            for (int i = 0; i < count; i++) UiaRaiseAutomationEvent(editor, events[i]);
            if (renamed) {
                VARIANT was, now;
                VariantInit(&was);
                if (SUCCEEDED(editor->GetPropertyValue(UIA_NamePropertyId, &now)))
                    UiaRaiseAutomationPropertyChangedEvent(editor, UIA_NamePropertyId, was, now);
                VariantClear(&now);
            }
            editor->Release();
            fragment->Release();
        }
        root->Release();
    }
    window->Release();
}

static void clear() {
    Write hold;
    free(doc.text);
    free(doc.ascii);
    free(doc.rows);
    free(doc.paragraphs);
    free(doc.spans);
    doc.text = nullptr;
    doc.ascii = nullptr;
    doc.rows = doc.paragraphs = nullptr;
    doc.spans = nullptr;
    doc.length = doc.row_count = doc.paragraph_count = doc.span_count = 0;
    doc.tab = doc.rev = doc.stamp = 0;
    doc.focused = doc.pending = false;
}

// Cost nothing until a screen reader, magnifier or test tool is listening.
extern "C" uint64_t fb_desktop_access_enabled(void) {
    bool on = UiaClientsAreListening();
    if (!on && doc.tab) clear();
    return on;
}

extern "C" uint64_t fb_desktop_access_focus(uint64_t host) {
    HWND hwnd = static_cast<HWND>(ui_win_hwnd_for_host(host));
    return hwnd && GetForegroundWindow() == hwnd;
}

static bool replace_text(const uint8_t *body, uint64_t size) {
    if (size > INT32_MAX / 4) return false;
    int bytes = static_cast<int>(size);
    int n = bytes ? MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(body), bytes, nullptr, 0) : 0;
    wchar_t *text = static_cast<wchar_t *>(malloc((static_cast<size_t>(n) + 1) * sizeof(wchar_t)));
    uint32_t *ascii = static_cast<uint32_t *>(malloc((static_cast<size_t>(n) / 256 + 2) * sizeof(uint32_t)));
    int lines = 1;
    if (text) {
        if (n) MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(body), bytes, text, n);
        text[n] = 0;
        for (int i = 0; i < n; i++) lines += text[i] == L'\n';
    }
    int *paragraphs = text ? static_cast<int *>(malloc(static_cast<size_t>(lines) * sizeof(int))) : nullptr;
    if (!text || !ascii || !paragraphs) { free(text); free(ascii); free(paragraphs); return false; }
    uint32_t at = 0;
    int line = 1;
    paragraphs[0] = 0;
    for (int i = 0; i < n; i++) {
        if (i % 256 == 0) ascii[i / 256] = at;
        at += static_cast<uint32_t>(utf8_size(text, i));
        if (text[i] == L'\n') paragraphs[line++] = i + 1;
    }
    if (n % 256 == 0) ascii[n / 256] = at;
    Write hold;
    free(doc.text);
    free(doc.ascii);
    free(doc.paragraphs);
    free(doc.rows);
    doc.text = text;
    doc.length = n;
    doc.ascii = ascii;
    doc.paragraphs = paragraphs;
    doc.paragraph_count = lines;
    doc.rows = nullptr;
    doc.row_count = doc.span_count = 0;
    doc.stamp = 0;
    return true;
}

// Tab zero means that a menu, dialog or start screen is in front. pkg/ui
// already describes those controls, so only hide the document.
extern "C" uint64_t fb_desktop_access_update(const uint8_t *body, uint64_t body_len, const uint8_t *title, uint64_t title_len,
    const uint8_t *, uint64_t, uint64_t tab, uint64_t rev, uint64_t anchor, uint64_t caret, uint64_t writing, uint64_t *reply, uint64_t count) {
    if (count < 2) return 0;
    if (!tab || !doc.hwnd) { if (!tab && doc.tab) clear(); return 0; }
    if (anchor > body_len || caret > body_len) return 0;
    bool replaced = doc.tab != tab || doc.rev != rev || !doc.text, arrived = !doc.tab, moved, renamed;
    if (replaced && !replace_text(body, body_len)) return 0;
    uint64_t result = 0;
    {
        Write hold;
        // A request against text that has changed since is no longer meaningful.
        if (replaced) doc.pending = false;
        doc.tab = tab;
        doc.rev = rev;
        doc.writing = writing & 1;
        int a = to_units(anchor), b = anchor == caret ? a : to_units(caret);
        moved = a != doc.anchor || b != doc.caret;
        doc.anchor = a;
        doc.caret = b;
        wchar_t name[300];
        int n = title_len < 900 ? MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(title), static_cast<int>(title_len), name, 299) : 0;
        name[n] = 0;
        renamed = wcscmp(name, doc.title) != 0;
        wcscpy_s(doc.title, 300, name);
        if (doc.pending) {
            doc.pending = false;
            reply[0] = to_bytes(clamp(doc.from, 0, doc.length));
            reply[1] = to_bytes(clamp(doc.to, 0, doc.length));
            result = 1;
        }
    }
    EVENTID events[3];
    int n = 0;
    if (replaced && !arrived) events[n++] = UIA_Text_TextChangedEventId;
    if (moved && !arrived) events[n++] = UIA_Text_TextSelectionChangedEventId;
    // A document that just appeared under the caret is a new focus target.
    if (arrived && doc.focused) events[n++] = UIA_AutomationFocusChangedEventId;
    raise(events, n, renamed && !arrived);
    return result;
}

// Report whether the wrapped rows for this layout are already here.
extern "C" uint64_t fb_desktop_editor_rows(uint64_t stamp, const uint64_t *starts, uint64_t count) {
    if (!doc.tab || !count) return doc.tab && doc.stamp == stamp;
    int *rows = count < INT32_MAX / 8 ? static_cast<int *>(malloc(static_cast<size_t>(count) * sizeof(int))) : nullptr;
    if (!rows) return 0;
    // Rows ascend, so one pass converts them all.
    uint64_t at = 0;
    int unit = 0, n = 0;
    for (uint64_t i = 0; i < count; i++) {
        while (unit < doc.length && at < starts[i]) at += static_cast<uint64_t>(utf8_size(doc.text, unit++));
        if (n && rows[n - 1] >= unit) continue;
        rows[n++] = unit;
    }
    Write hold;
    free(doc.rows);
    doc.rows = rows;
    if (rows[0]) rows[0] = 0;
    doc.row_count = n;
    doc.stamp = stamp;
    return 1;
}

// Boxes are in sixteenths of a point: the editor, then its caret. Six values
// per visible run follow: start, end, x, y, width and height.
extern "C" void fb_desktop_editor_layout(uint64_t host, uint64_t focused, const uint64_t *box, uint64_t box_count, const uint64_t *runs, uint64_t run_count) {
    static HWND caret_owner;
    static int caret_height;
    HWND hwnd = static_cast<HWND>(ui_win_hwnd_for_host(host));
    if (box_count < 8) return;
    auto pt = [](uint64_t v) { return static_cast<float>(static_cast<int64_t>(v)) / 16.0f; };
    float scale = hwnd ? blood_ui_ui_scale(host) * static_cast<float>(GetDpiForWindow(hwnd)) / 96.0f : 1.0f;
    bool active = hwnd && focused && GetForegroundWindow() == hwnd;

    // An invisible system caret tells Magnifier and similar tools where
    // someone is typing. FullBleed keeps drawing its own.
    int height = static_cast<int>(pt(box[7]) * scale);
    if (caret_owner && (!active || height <= 0 || caret_owner != hwnd || caret_height != height)) {
        DestroyCaret();
        caret_owner = nullptr;
    }
    if (active && height > 0) {
        if (!caret_owner && CreateCaret(hwnd, nullptr, 1, height)) { caret_owner = hwnd; caret_height = height; }
        POINT now, next = { static_cast<LONG>(pt(box[4]) * scale), static_cast<LONG>(pt(box[5]) * scale) };
        if (caret_owner && (!GetCaretPos(&now) || now.x != next.x || now.y != next.y)) SetCaretPos(next.x, next.y);
    }

    bool gained;
    {
        Write hold;
        gained = active && !doc.focused;
        doc.focused = active;
        doc.hwnd = hwnd;
        doc.scale = scale;
        doc.box = { pt(box[0]), pt(box[1]), pt(box[2]), pt(box[3]) };
        current_host = host;
        if (!doc.tab) return;
        int n = static_cast<int>(run_count / 6);
        Span *spans = static_cast<Span *>(realloc(doc.spans, (static_cast<size_t>(n) + 1) * sizeof(Span)));
        if (!spans) return;
        doc.spans = spans;
        doc.span_count = n;
        for (int i = 0; i < n; i++) {
            const uint64_t *r = runs + i * 6;
            spans[i] = { to_units(r[0]), to_units(r[1]), pt(r[2]), pt(r[3]), pt(r[4]), pt(r[5]) };
        }
    }
    EVENTID event = UIA_AutomationFocusChangedEventId;
    if (gained) raise(&event, 1, false);
}
