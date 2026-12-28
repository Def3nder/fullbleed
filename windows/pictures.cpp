// WIC, Direct2D and WinHTTP do blocking work on a worker. Blood owns the
// document cache, transfer budget, local file reads, GPU uploads and views.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d2d1_3.h>
#include <dwrite_3.h>
#include <objbase.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <winhttp.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// No C++ runtime: plain allocations, and this small owner for COM pointers.
template <class T> struct Com {
    T *p = nullptr;
    Com() {}
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    ~Com() { reset(); }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    T *operator->() const { return p; }
    T **out() { reset(); return &p; }
    void **raw() { return reinterpret_cast<void **>(out()); }
    explicit operator bool() const { return p != nullptr; }
};

struct Apartment {
    HRESULT hr;
    Apartment() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

struct Bytes { uint8_t *data; size_t size, room; };
struct Raster { uint8_t *rgba; uint32_t w, h; };

static bool append(Bytes *b, const void *data, size_t n) {
    if (n > b->room - b->size) {
        size_t room = b->room ? b->room : 65536;
        while (room - b->size < n) room *= 2;
        uint8_t *p = static_cast<uint8_t *>(realloc(b->data, room));
        if (!p) return false;
        b->data = p;
        b->room = room;
    }
    memcpy(b->data + b->size, data, n);
    b->size += n;
    return true;
}

static void release(Bytes *b) { free(b->data); *b = {}; }

// ---------------------------------------------------------------------------
// Animated GIFs. WIC exposes raw frames, so compose them here.
struct Animation {
    Bytes source;
    IWICImagingFactory *wic;
    IWICBitmapDecoder *decoder;
    uint8_t *canvas, *saved;
    uint32_t w, h, count, index;
    uint32_t left, top, fw, fh, disposal;
    uint32_t loops; // Remaining passes. Zero repeats forever.
    bool endless;
};

struct Picture {
    Bytes input;
    Raster result;
    Animation *frames;
    int delay;
    char *url, *path;
    size_t limit;
    volatile LONG done, cancelled;
    bool figure;
};

static bool valid_size(uint64_t w, uint64_t h) {
    return w && h && w <= 32768 && h <= 32768 && w * h <= 32000000;
}

static void fit(uint32_t *w, uint32_t *h, uint32_t limit) {
    uint32_t side = *w > *h ? *w : *h;
    if (side <= limit) return;
    *w = static_cast<uint32_t>(static_cast<uint64_t>(*w) * limit / side);
    *h = static_cast<uint32_t>(static_cast<uint64_t>(*h) * limit / side);
    if (!*w) *w = 1;
    if (!*h) *h = 1;
}

static bool make_factory(IWICImagingFactory **wic) {
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic)));
}

static bool read_rgba(IWICImagingFactory *wic, IWICBitmapSource *source, Raster *out, uint32_t limit) {
    uint32_t w = 0, h = 0;
    if (FAILED(source->GetSize(&w, &h)) || !valid_size(w, h)) return false;
    fit(&w, &h, limit);
    // Convert first. Scaling a paletted source would interpolate its indices.
    Com<IWICFormatConverter> convert;
    if (FAILED(wic->CreateFormatConverter(convert.out())) || FAILED(convert->Initialize(source, GUID_WICPixelFormat32bppRGBA,
        WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    Com<IWICBitmapScaler> scale;
    if (FAILED(wic->CreateBitmapScaler(scale.out())) ||
        FAILED(scale->Initialize(convert.p, w, h, WICBitmapInterpolationModeFant))) return false;
    Com<IWICFormatConverter> straight;
    if (FAILED(wic->CreateFormatConverter(straight.out())) || FAILED(straight->Initialize(scale.p, GUID_WICPixelFormat32bppRGBA,
        WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    size_t size = static_cast<size_t>(w) * h * 4;
    uint8_t *pixels = static_cast<uint8_t *>(malloc(size));
    if (!pixels) return false;
    if (FAILED(straight->CopyPixels(nullptr, w * 4, static_cast<UINT>(size), pixels))) { free(pixels); return false; }
    *out = { pixels, w, h };
    return true;
}

static uint32_t metadata(IWICMetadataQueryReader *reader, const wchar_t *name, uint32_t fallback) {
    PROPVARIANT v;
    PropVariantInit(&v);
    if (reader && SUCCEEDED(reader->GetMetadataByName(name, &v))) {
        if (v.vt == VT_UI1) fallback = v.bVal;
        else if (v.vt == VT_UI2) fallback = v.uiVal;
        else if (v.vt == VT_UI4) fallback = v.ulVal;
    }
    PropVariantClear(&v);
    return fallback;
}

static void close_animation(Animation *a) {
    if (!a) return;
    if (a->decoder) a->decoder->Release();
    if (a->wic) a->wic->Release();
    release(&a->source);
    free(a->canvas);
    free(a->saved);
    free(a);
}

// Compose a->index onto the canvas and return its delay in milliseconds.
static int compose(Animation *a) {
    size_t size = static_cast<size_t>(a->w) * a->h * 4;
    if (a->index == 0) memset(a->canvas, 0, size);
    else if (a->disposal == 2) {
        for (uint32_t y = 0; y < a->fh; y++) memset(a->canvas + (static_cast<size_t>(a->top + y) * a->w + a->left) * 4, 0, a->fw * 4);
    } else if (a->disposal == 3) memcpy(a->canvas, a->saved, size);
    Com<IWICBitmapFrameDecode> frame;
    Com<IWICMetadataQueryReader> reader;
    if (FAILED(a->decoder->GetFrame(a->index, frame.out()))) return -1;
    (void)frame->GetMetadataQueryReader(reader.out());
    a->left = metadata(reader.p, L"/imgdesc/Left", 0);
    a->top = metadata(reader.p, L"/imgdesc/Top", 0);
    a->disposal = metadata(reader.p, L"/grctlext/Disposal", 0);
    int delay = static_cast<int>(metadata(reader.p, L"/grctlext/Delay", 0)) * 10;
    Raster patch = {};
    if (!read_rgba(a->wic, frame.p, &patch, 32768)) return -1;
    if (a->disposal == 3) memcpy(a->saved, a->canvas, size);
    if (a->left > a->w) a->left = a->w;
    if (a->top > a->h) a->top = a->h;
    a->fw = patch.w < a->w - a->left ? patch.w : a->w - a->left;
    a->fh = patch.h < a->h - a->top ? patch.h : a->h - a->top;
    for (uint32_t y = 0; y < a->fh; y++) {
        const uint8_t *from = patch.rgba + static_cast<size_t>(y) * patch.w * 4;
        uint8_t *to = a->canvas + (static_cast<size_t>(a->top + y) * a->w + a->left) * 4;
        for (uint32_t x = 0; x < a->fw; x++) if (from[x * 4 + 3]) memcpy(to + x * 4, from + x * 4, 4);
    }
    free(patch.rgba);
    return delay < 20 ? 100 : delay;
}

// Preview shows animations at up to 1536 px, sampled without filtering.
static Raster snapshot(const Animation *a) {
    uint32_t w = a->w, h = a->h;
    fit(&w, &h, 1536);
    uint8_t *rgba = static_cast<uint8_t *>(malloc(static_cast<size_t>(w) * h * 4));
    if (!rgba) return {};
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = a->canvas + static_cast<size_t>(static_cast<uint64_t>(y) * a->h / h) * a->w * 4;
        for (uint32_t x = 0; x < w; x++) memcpy(rgba + (static_cast<size_t>(y) * w + x) * 4, row + static_cast<uint64_t>(x) * a->w / w * 4, 4);
    }
    return { rgba, w, h };
}

static bool open_stream(IWICImagingFactory *wic, const uint8_t *data, size_t size, Com<IWICStream> &stream) {
    return size <= UINT32_MAX && SUCCEEDED(wic->CreateStream(stream.out())) &&
        SUCCEEDED(stream->InitializeFromMemory(const_cast<uint8_t *>(data), static_cast<DWORD>(size)));
}

static bool start_animation(Picture *p, IWICImagingFactory *wic, IWICBitmapDecoder *probe) {
    Com<IWICMetadataQueryReader> info;
    (void)probe->GetMetadataQueryReader(info.out());
    Animation *a = static_cast<Animation *>(calloc(1, sizeof(Animation)));
    if (!a) return false;
    a->w = metadata(info.p, L"/logscrdesc/Width", 0);
    a->h = metadata(info.p, L"/logscrdesc/Height", 0);
    a->loops = 1;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (info && SUCCEEDED(info->GetMetadataByName(L"/appext/Data", &v)) && v.vt == (VT_UI1 | VT_VECTOR) && v.caub.cElems >= 4 && v.caub.pElems[1] == 1) {
        a->loops = v.caub.pElems[2] | v.caub.pElems[3] << 8;
        a->endless = !a->loops;
        if (!a->endless) a->loops++;
    }
    PropVariantClear(&v);
    size_t size = static_cast<size_t>(a->w) * a->h * 4;
    // The decoder reads lazily, so it needs bytes that outlive p->input.
    Com<IWICStream> stream;
    bool ok = valid_size(a->w, a->h) && (a->canvas = static_cast<uint8_t *>(calloc(1, size))) &&
        (a->saved = static_cast<uint8_t *>(calloc(1, size))) && append(&a->source, p->input.data, p->input.size) &&
        open_stream(wic, a->source.data, a->source.size, stream) &&
        SUCCEEDED(wic->CreateDecoder(GUID_ContainerFormatGif, nullptr, &a->decoder)) &&
        SUCCEEDED(a->decoder->Initialize(stream.p, WICDecodeMetadataCacheOnDemand)) && SUCCEEDED(a->decoder->GetFrameCount(&a->count));
    if (ok) {
        a->wic = wic;
        wic->AddRef();
        p->delay = compose(a);
        ok = p->delay >= 0;
    }
    if (ok) p->result = snapshot(a);
    if (!ok || !p->result.rgba) { close_animation(a); return false; }
    p->frames = a;
    return true;
}

static void advance_animation(Picture *p) {
    Animation *a = p->frames;
    if (a->index + 1 < a->count) a->index++;
    else if (a->endless || a->loops > 1) { a->index = 0; if (!a->endless) a->loops--; }
    else p->delay = -1;
    if (p->delay >= 0) p->delay = compose(a);
    p->result = snapshot(a);
}

// ---------------------------------------------------------------------------
// FullBleed's own diagrams, equations and badges. Direct2D draws the shapes.
// It has no SVG text, so walk the document and place labels with DirectWrite.
struct Style {
    D2D1_MATRIX_3X2_F matrix;
    uint32_t fill;
    float opacity, size, x, y;
    wchar_t family[64];
    int anchor;
    bool bold, italic;
};

struct Tag { const char *name, *attributes, *end; size_t name_size; bool closing, empty; };

static const char *next_tag(const char *p, const char *end, Tag *tag) {
    while (p < end && *p != '<') p++;
    if (p >= end) return nullptr;
    const char *stop = p + 1;
    for (char quote = 0; stop < end && (quote || *stop != '>'); stop++) {
        if (quote) { if (*stop == quote) quote = 0; }
        else if (*stop == '"' || *stop == '\'') quote = *stop;
    }
    if (stop >= end) return nullptr;
    *tag = {};
    tag->closing = p[1] == '/';
    tag->name = p + 1 + tag->closing;
    const char *q = tag->name;
    while (q < stop && *q != ' ' && *q != '/' && *q != '\n' && *q != '\t') q++;
    tag->name_size = static_cast<size_t>(q - tag->name);
    tag->attributes = q;
    tag->end = stop;
    tag->empty = stop[-1] == '/';
    return stop + 1;
}

static bool named(const Tag &t, const char *name) { return t.name_size == strlen(name) && !memcmp(t.name, name, t.name_size); }

static bool attribute(const Tag &t, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    const char *p = t.attributes;
    while (p < t.end) {
        while (p < t.end && (*p == ' ' || *p == '\n' || *p == '\t' || *p == '/')) p++;
        const char *key = p;
        while (p < t.end && *p != '=') p++;
        size_t size = static_cast<size_t>(p - key);
        if (p + 1 >= t.end) return false;
        char quote = *++p;
        if (quote != '\'' && quote != '"') return false;
        const char *value = ++p;
        while (p < t.end && *p != quote) p++;
        if (size == n && !memcmp(key, name, n)) {
            size = static_cast<size_t>(p - value);
            if (size >= cap) return false;
            memcpy(out, value, size);
            out[size] = 0;
            return true;
        }
        p++;
    }
    return false;
}

static float number(const Tag &t, const char *name, float fallback) {
    char value[64];
    return attribute(t, name, value, sizeof value) ? static_cast<float>(atof(value)) : fallback;
}

static bool parse_color(const char *s, uint32_t *out) {
    if (*s == '#') {
        size_t n = strlen(++s);
        char *end;
        uint32_t v = static_cast<uint32_t>(strtoul(s, &end, 16));
        if (*end || (n != 3 && n != 6)) return false;
        if (n == 3) v = (v >> 8 & 15) * 0x110000 | (v >> 4 & 15) * 0x1100 | (v & 15) * 0x11;
        *out = v;
        return true;
    }
    static const struct { const char *name; uint32_t rgb; } names[] = {
        {"black",0},{"white",0xffffff},{"red",0xff0000},{"green",0x008000},{"blue",0x0000ff},{"yellow",0xffff00},
        {"orange",0xffa500},{"purple",0x800080},{"violet",0xee82ee},{"pink",0xffc0cb},{"brown",0xa52a2a},{"cyan",0x00ffff},
        {"magenta",0xff00ff},{"gray",0x808080},{"grey",0x808080},{"lightgray",0xd3d3d3},{"darkgray",0xa9a9a9},{"lime",0x00ff00},
        {"teal",0x008080},{"olive",0x808000},{"navy",0x000080},{"maroon",0x800000},{"silver",0xc0c0c0},{"gold",0xffd700},
        {"crimson",0xdc143c},{"indigo",0x4b0082},{"tomato",0xff6347},{"salmon",0xfa8072},{"coral",0xff7f50},{"turquoise",0x40e0d0},
        {"darkred",0x8b0000},{"darkgreen",0x006400},{"darkblue",0x00008b},{"lightblue",0xadd8e6},{"lightgreen",0x90ee90},
        {"skyblue",0x87ceeb},{"steelblue",0x4682b4},{"royalblue",0x4169e1},{"slategray",0x708090},{"darkorange",0xff8c00},
    };
    for (const auto &entry : names) if (!_stricmp(s, entry.name)) { *out = entry.rgb; return true; }
    return false;
}

static D2D1_MATRIX_3X2_F parse_transform(const char *s) {
    D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Identity();
    for (const char *p = s; (p = strpbrk(p, "tsrm"));) {
        const char *open = strchr(p, '(');
        if (!open) break;
        float v[6] = {};
        int n = 0;
        const char *q = open + 1;
        while (*q && *q != ')') {
            char *end;
            float value = strtof(q, &end);
            if (end == q) { q++; continue; }
            if (n < 6) v[n++] = value;
            q = end;
        }
        D2D1_MATRIX_3X2_F step = D2D1::Matrix3x2F::Identity();
        if (!strncmp(p, "translate", 9)) step = D2D1::Matrix3x2F::Translation(v[0], v[1]);
        else if (!strncmp(p, "scale", 5)) step = D2D1::Matrix3x2F::Scale(v[0], n > 1 ? v[1] : v[0]);
        else if (!strncmp(p, "rotate", 6)) step = D2D1::Matrix3x2F::Rotation(v[0], D2D1::Point2F(v[1], v[2]));
        else if (!strncmp(p, "matrix", 6)) step = D2D1::Matrix3x2F(v[0], v[1], v[2], v[3], v[4], v[5]);
        m = step * m;
        if (!*q) break;
        p = q + 1;
    }
    return m;
}

// The figure code measures with the Mac's fonts. Arial shares Helvetica's
// widths, and the rest have a close counterpart in every Windows install.
static void set_family(Style *s, const char *value) {
    static const struct { const char *from; const wchar_t *to; } fonts[] = {
        {"Helvetica", L"Arial"}, {"Menlo", L"Consolas"}, {"Snell Roundhand", L"Segoe Script"},
    };
    size_t n = strcspn(value, ",");
    for (const auto &font : fonts) if (n == strlen(font.from) && !strncmp(value, font.from, n)) { wcscpy_s(s->family, 64, font.to); return; }
    int size = MultiByteToWideChar(CP_UTF8, 0, value, static_cast<int>(n), s->family, 63);
    s->family[size] = 0;
}

static void inherit(Style *s, const Tag &t) {
    char v[256];
    if (attribute(t, "transform", v, sizeof v)) s->matrix = parse_transform(v) * s->matrix;
    if (attribute(t, "fill", v, sizeof v)) parse_color(v, &s->fill);
    if (attribute(t, "font-family", v, sizeof v)) set_family(s, v);
    if (attribute(t, "font-style", v, sizeof v)) s->italic = !strcmp(v, "italic");
    if (attribute(t, "font-weight", v, sizeof v)) s->bold = !strncmp(v, "bold", 4) || atoi(v) >= 600;
    if (attribute(t, "text-anchor", v, sizeof v)) s->anchor = !strcmp(v, "middle") ? 1 : !strcmp(v, "end") ? 2 : 0;
    s->size = number(t, "font-size", s->size);
    s->opacity *= number(t, "opacity", 1.0f);
}

static wchar_t *plain_text(const char *from, const char *to, uint32_t *length) {
    char *buf = static_cast<char *>(malloc(static_cast<size_t>(to - from) + 1));
    if (!buf) return nullptr;
    char *w = buf;
    static const struct { const char *code; char ch; } entities[] = { {"&amp;",'&'},{"&lt;",'<'},{"&gt;",'>'},{"&quot;",'"'},{"&apos;",'\''},{"&#39;",'\''} };
    while (from < to) {
        bool found = false;
        if (*from == '&') for (const auto &e : entities) {
            size_t n = strlen(e.code);
            if (static_cast<size_t>(to - from) >= n && !memcmp(from, e.code, n)) { *w++ = e.ch; from += n; found = true; break; }
        }
        if (!found) *w++ = *from++;
    }
    int size = static_cast<int>(w - buf), n = size ? MultiByteToWideChar(CP_UTF8, 0, buf, size, nullptr, 0) : 0;
    wchar_t *wide = static_cast<wchar_t *>(malloc((static_cast<size_t>(n) + 1) * sizeof(wchar_t)));
    if (wide) { if (n) MultiByteToWideChar(CP_UTF8, 0, buf, size, wide, n); wide[n] = 0; *length = static_cast<uint32_t>(n); }
    free(buf);
    return wide;
}

static void draw_label(ID2D1DeviceContext5 *target, IDWriteFactory *write, const Style &s, const char *from, const char *to) {
    uint32_t n = 0;
    wchar_t *text = plain_text(from, to, &n);
    Com<IDWriteTextFormat> format;
    Com<IDWriteTextLayout> layout;
    Com<ID2D1SolidColorBrush> brush;
    DWRITE_TEXT_METRICS size;
    DWRITE_LINE_METRICS line;
    UINT32 lines = 0;
    if (text && n && SUCCEEDED(write->CreateTextFormat(s.family, nullptr, s.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            s.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, s.size, L"", format.out())) &&
        SUCCEEDED(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) &&
        SUCCEEDED(write->CreateTextLayout(text, n, format.p, 100000.0f, 1000.0f, layout.out())) &&
        SUCCEEDED(layout->GetMetrics(&size)) && SUCCEEDED(layout->GetLineMetrics(&line, 1, &lines)) &&
        SUCCEEDED(target->CreateSolidColorBrush(D2D1::ColorF(s.fill, s.opacity), brush.out()))) {
        float x = s.x - (s.anchor == 1 ? size.widthIncludingTrailingWhitespace * 0.5f : s.anchor == 2 ? size.widthIncludingTrailingWhitespace : 0.0f);
        target->SetTransform(s.matrix);
        target->DrawTextLayout(D2D1::Point2F(x, s.y - line.baseline), layout.p, brush.p, D2D1_DRAW_TEXT_OPTIONS_NONE);
    }
    free(text);
}

static bool draw_shapes(ID2D1DeviceContext5 *target, const char *data, size_t size, D2D1_SIZE_F view, const D2D1_MATRIX_3X2_F &matrix) {
    Com<IStream> stream;
    Com<ID2D1SvgDocument> doc;
    *stream.out() = SHCreateMemStream(reinterpret_cast<const BYTE *>(data), static_cast<UINT>(size));
    if (!stream || FAILED(target->CreateSvgDocument(stream.p, view, doc.out()))) return false;
    target->SetTransform(matrix);
    target->DrawSvgDocument(doc.p);
    return true;
}

static bool draw_figure(Picture *p, IWICImagingFactory *wic) {
    const char *data = reinterpret_cast<const char *>(p->input.data), *end = data + p->input.size;
    Tag root;
    const char *body = next_tag(data, end, &root);
    if (!body || !named(root, "svg")) return false;
    float w = number(root, "width", 0), h = number(root, "height", 0);
    if (!(w >= 1 && h >= 1 && w <= 32768 && h <= 32768 && w * h <= 32000000)) return false;
    // Keep small labels sharp on high-density displays and when zoomed.
    float side = w > h ? w : h, scale = (side * 2 < 2048 ? side * 2 : 2048) / side;
    uint32_t pw = static_cast<uint32_t>(w * scale), ph = static_cast<uint32_t>(h * scale);
    if (!pw) pw = 1;
    if (!ph) ph = 1;
    Com<IWICBitmap> bitmap;
    Com<ID2D1Factory> factory;
    Com<ID2D1RenderTarget> base;
    Com<ID2D1DeviceContext5> target;
    Com<IDWriteFactory> write;
    if (FAILED(wic->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bitmap.out())) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.out())) ||
        FAILED(factory->CreateWicBitmapRenderTarget(bitmap.p, D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f), base.out())) ||
        FAILED(base->QueryInterface(IID_PPV_ARGS(target.out()))) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(write.out())))) return false;
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0, 0.0f));
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    D2D1_MATRIX_3X2_F zoom = D2D1::Matrix3x2F::Scale(scale, scale);
    bool ok = true;
    // Direct2D only sees shapes. Labels are always the topmost layer.
    Bytes shapes = {};
    const char *copied = data;
    Tag t;
    for (const char *q = data; ok && (q = next_tag(q, end, &t));) {
        if (t.closing || !named(t, "text")) continue;
        ok = append(&shapes, copied, static_cast<size_t>(t.name - 1 - copied));
        while (q && !(t.closing && named(t, "text"))) q = t.empty ? q : next_tag(q, end, &t);
        if (!q) break;
        copied = q;
    }
    ok = ok && append(&shapes, copied, static_cast<size_t>(end - copied)) &&
        draw_shapes(target.p, reinterpret_cast<char *>(shapes.data), shapes.size, D2D1::SizeF(w, h), zoom);
    release(&shapes);
    static const int depth = 64;
    Style *stack = static_cast<Style *>(calloc(depth, sizeof(Style)));
    int top = 0;
    if (stack) {
        stack[0].matrix = zoom;
        stack[0].opacity = 1;
        stack[0].size = 16;
        wcscpy_s(stack[0].family, 64, L"Arial");
    }
    for (const char *q = body; ok && stack && (q = next_tag(q, end, &t));) {
        if (named(t, "g")) {
            if (t.closing) { if (top) top--; continue; }
            if (t.empty) continue;
            if (top + 1 >= depth) { ok = false; break; }
            stack[top + 1] = stack[top];
            inherit(&stack[++top], t);
        } else if (named(t, "text") && !t.closing && !t.empty) {
            Style s = stack[top];
            inherit(&s, t);
            s.opacity *= number(t, "fill-opacity", 1.0f);
            s.x = number(t, "x", 0);
            s.y = number(t, "y", 0);
            const char *from = q, *to = static_cast<const char *>(memchr(q, '<', static_cast<size_t>(end - q)));
            if (!to) break;
            if (s.size > 0) draw_label(target.p, write.p, s, from, to);
        }
    }
    free(stack);
    ok = SUCCEEDED(target->EndDraw()) && ok && stack;
    return ok && read_rgba(wic, bitmap.p, &p->result, 2048);
}

// ---------------------------------------------------------------------------
// Only FullBleed's generated artwork can reach the SVG path. Files and network
// responses always go through this explicit raster allowlist.
enum { NONE, PNG, JPEG, WEBP, GIF, BMP, SVG };

static int sniff(const Picture *p) {
    const uint8_t *d = p->input.data;
    if (p->input.size < 12) return NONE;
    if (p->figure) return SVG;
    if (!memcmp(d, "\x89PNG\r\n\x1a\n", 8)) return PNG;
    if (!memcmp(d, "\xff\xd8\xff", 3)) return JPEG;
    if (!memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) return WEBP;
    if (!memcmp(d, "GIF8", 4)) return GIF;
    return !memcmp(d, "BM", 2) ? BMP : NONE;
}

static int decode(Picture *p) {
    int type = sniff(p);
    Com<IWICImagingFactory> wic;
    if (!type || !make_factory(wic.out())) return NONE;
    if (type == SVG) return draw_figure(p, wic.p) ? SVG : NONE;
    static const GUID *const containers[] = { nullptr, &GUID_ContainerFormatPng, &GUID_ContainerFormatJpeg,
        &GUID_ContainerFormatWebp, &GUID_ContainerFormatGif, &GUID_ContainerFormatBmp };
    Com<IWICStream> stream;
    Com<IWICBitmapDecoder> decoder;
    Com<IWICBitmapFrameDecode> frame;
    UINT count = 0;
    if (!open_stream(wic.p, p->input.data, p->input.size, stream) || FAILED(wic->CreateDecoder(*containers[type], nullptr, decoder.out())) ||
        FAILED(decoder->Initialize(stream.p, WICDecodeMetadataCacheOnDemand)) || FAILED(decoder->GetFrameCount(&count)) || !count) return NONE;
    if (type == GIF && count > 1 && p->limit && start_animation(p, wic.p, decoder.p)) return type;
    return SUCCEEDED(decoder->GetFrame(0, frame.out())) && read_rgba(wic.p, frame.p, &p->result, 2048) ? type : NONE;
}

// ---------------------------------------------------------------------------
struct Internet {
    HINTERNET h = nullptr;
    ~Internet() { if (h) WinHttpCloseHandle(h); }
};

static bool fetch(Picture *p) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p->url, -1, nullptr, 0);
    wchar_t *url = n > 1 ? static_cast<wchar_t *>(malloc(static_cast<size_t>(n) * sizeof(wchar_t))) : nullptr;
    if (!url) return false;
    MultiByteToWideChar(CP_UTF8, 0, p->url, -1, url, n);
    URL_COMPONENTS parts = {};
    parts.dwStructSize = sizeof parts;
    wchar_t host[256];
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.dwUserNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    bool ok = WinHttpCrackUrl(url, 0, 0, &parts) && !parts.dwUserNameLength &&
        (parts.nScheme == INTERNET_SCHEME_HTTP || parts.nScheme == INTERNET_SCHEME_HTTPS);
    if (ok) if (wchar_t *mark = wcschr(parts.lpszUrlPath, L'#')) *mark = 0;
    Internet session, connection, request;
    ok = ok && (session.h = WinHttpOpen(L"FullBleed", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0)) &&
        WinHttpSetTimeouts(session.h, 10000, 10000, 10000, 10000) &&
        (connection.h = WinHttpConnect(session.h, host, parts.nPort, 0)) &&
        (request.h = WinHttpOpenRequest(connection.h, L"GET", parts.dwUrlPathLength ? parts.lpszUrlPath : L"/", nullptr, nullptr, nullptr,
            parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
    // No cookies, and never answer a server's challenge with a Windows login.
    DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION, hops = 5;
    ULONGLONG until = GetTickCount64() + 25000;
    DWORD status = 0, size = sizeof status;
    ok = ok && WinHttpSetOption(request.h, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off) &&
        WinHttpSetOption(request.h, WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS, &hops, sizeof hops) &&
        WinHttpSendRequest(request.h, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(request.h, nullptr) &&
        WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr) &&
        status >= 200 && status < 300;
    free(url);
    uint8_t *chunk = ok ? static_cast<uint8_t *>(malloc(65536)) : nullptr;
    ok = chunk != nullptr;
    for (DWORD got = 0; ok; ) {
        ok = !p->cancelled && GetTickCount64() < until && WinHttpReadData(request.h, chunk, 65536, &got);
        if (!ok || !got) break;
        ok = got <= p->limit - p->input.size && append(&p->input, chunk, got);
    }
    free(chunk);
    return ok;
}

extern "C" void fb_picture_read(uint64_t job, const uint8_t *path, uint64_t len);

extern "C" void fb_picture_supply(Picture *p, const uint8_t *bytes, uint64_t len) {
    if (len <= p->limit && !p->cancelled) append(&p->input, bytes, len);
}

static TP_CALLBACK_ENVIRON *workers() {
    static TP_CALLBACK_ENVIRON env;
    static PTP_POOL pool;
    if (!pool && (pool = CreateThreadpool(nullptr))) {
        SetThreadpoolThreadMaximum(pool, 2);
        InitializeThreadpoolEnvironment(&env);
        SetThreadpoolCallbackPool(&env, pool);
    }
    return pool ? &env : nullptr;
}

static void CALLBACK work(PTP_CALLBACK_INSTANCE, void *arg) {
    Picture *p = static_cast<Picture *>(arg);
    {
        Apartment com;
        if (p->path && !p->cancelled) fb_picture_read(reinterpret_cast<uintptr_t>(p), reinterpret_cast<uint8_t *>(p->path), strlen(p->path));
        if ((!p->url || fetch(p)) && !p->cancelled) decode(p);
    }
    free(p->path);
    free(p->url);
    p->path = p->url = nullptr;
    if (!p->result.rgba || p->figure) release(&p->input);
    InterlockedExchange(&p->done, 1);
}

static char *copy_string(const uint8_t *data, uint64_t len) {
    char *s = static_cast<char *>(malloc(len + 1));
    if (s) { memcpy(s, data, len); s[len] = 0; }
    return s;
}

// Sources are bytes, a URL, generated artwork and a file, in that order.
extern "C" uint64_t fb_picture_start(const uint8_t *data, uint64_t len, uint64_t source, uint64_t limit) {
    if (!len || len > limit || limit > UINT32_MAX) return 0;
    TP_CALLBACK_ENVIRON *env = workers();
    Picture *p = env ? static_cast<Picture *>(calloc(1, sizeof(Picture))) : nullptr;
    if (!p) return 0;
    p->limit = limit;
    p->figure = source == 2;
    bool ok = source == 1 ? (p->url = copy_string(data, len)) != nullptr :
        source == 3 ? (p->path = copy_string(data, len)) != nullptr : append(&p->input, data, len);
    if (ok && TrySubmitThreadpoolCallback(work, p, env)) return reinterpret_cast<uintptr_t>(p);
    free(p->url);
    free(p->path);
    release(&p->input);
    free(p);
    return 0;
}

extern "C" uint64_t fb_picture_poll(Picture *p, uint64_t cancel, uint64_t *size, uint64_t n) {
    if (cancel) InterlockedExchange(&p->cancelled, 1);
    if (!InterlockedCompareExchange(&p->done, 0, 0)) return 0;
    if (p->result.rgba && n >= 2) {
        size[0] = p->result.w;
        size[1] = p->result.h;
        if (n >= 3) size[2] = p->input.size;
        if (n >= 4) size[3] = p->frames && p->delay >= 0 ? static_cast<uint64_t>(p->delay > 33 ? p->delay : 33) : 0;
    }
    return 1;
}

extern "C" void fb_picture_source(Picture *p, uint8_t *dst, uint64_t capacity) {
    if (capacity && p->input.size == capacity) memcpy(dst, p->input.data, capacity);
}

// A retained animation stays idle until Blood schedules the next frame.
extern "C" void fb_picture_frame(Picture *p, uint8_t *rgba, uint64_t capacity) {
    release(&p->input);
    if (p->result.rgba && capacity == static_cast<uint64_t>(p->result.w) * p->result.h * 4) memcpy(rgba, p->result.rgba, capacity);
    free(p->result.rgba);
    p->result = {};
}

static void CALLBACK step(PTP_CALLBACK_INSTANCE, void *arg) {
    Picture *p = static_cast<Picture *>(arg);
    {
        Apartment com;
        if (!p->cancelled) advance_animation(p);
    }
    InterlockedExchange(&p->done, 1);
}

extern "C" void fb_picture_advance(Picture *p) {
    InterlockedExchange(&p->done, 0);
    if (!p->frames || !TrySubmitThreadpoolCallback(step, p, workers())) InterlockedExchange(&p->done, 1);
}

extern "C" void fb_picture_take(Picture *p, uint8_t *rgba, uint64_t capacity) {
    fb_picture_frame(p, rgba, capacity);
    close_animation(p->frames);
    free(p);
}

// ---------------------------------------------------------------------------
// Validate with the same raster-only decoder and pixel limits as Preview.
extern "C" uint64_t fb_picture_validate(const uint8_t *data, uint64_t len) {
    if (!data || !len || len > UINT32_MAX) return 0;
    Apartment com;
    Picture p = {};
    p.input = { const_cast<uint8_t *>(data), static_cast<size_t>(len), static_cast<size_t>(len) };
    int type = decode(&p);
    free(p.result.rgba);
    return static_cast<uint64_t>(type);
}

static uint8_t *encode_png(IWICImagingFactory *wic, IWICBitmapSource *source, size_t *size) {
    Com<IStream> stream;
    Com<IWICBitmapEncoder> encoder;
    Com<IWICBitmapFrameEncode> frame;
    HGLOBAL memory = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.out())) || FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.out())) ||
        FAILED(encoder->Initialize(stream.p, WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(frame.out(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) || FAILED(frame->WriteSource(source, nullptr)) || FAILED(frame->Commit()) ||
        FAILED(encoder->Commit()) || FAILED(GetHGlobalFromStream(stream.p, &memory))) return nullptr;
    STATSTG info;
    if (FAILED(stream->Stat(&info, STATFLAG_NONAME))) return nullptr;
    size_t n = static_cast<size_t>(info.cbSize.QuadPart);
    uint8_t *copy = static_cast<uint8_t *>(malloc(n));
    const void *data = copy ? GlobalLock(memory) : nullptr;
    if (!data) { free(copy); return nullptr; }
    memcpy(copy, data, n);
    GlobalUnlock(memory);
    *size = n;
    return copy;
}

// Re-encode the exact raster we decoded earlier. Never copy arbitrary original
// bytes, metadata or animated frames into a shared document.
extern "C" uint64_t fb_picture_png(const uint8_t *src, uint64_t len, uint8_t *dst, uint64_t cap) {
    if (!len || len > UINT32_MAX) return 0;
    Apartment com;
    Picture p = {};
    p.input = { const_cast<uint8_t *>(src), static_cast<size_t>(len), static_cast<size_t>(len) };
    Com<IWICImagingFactory> wic;
    Com<IWICBitmap> bitmap;
    size_t n = 0;
    if (decode(&p) && make_factory(wic.out()) && SUCCEEDED(wic->CreateBitmapFromMemory(p.result.w, p.result.h, GUID_WICPixelFormat32bppRGBA,
        p.result.w * 4, p.result.w * p.result.h * 4, p.result.rgba, bitmap.out()))) {
        uint8_t *png = encode_png(wic.p, bitmap.p, &n);
        if (png && n <= cap) memcpy(dst, png, n);
        else n = 0;
        free(png);
    }
    free(p.result.rgba);
    return n;
}

// A packed DIB is a BMP file without its 14-byte header.
extern "C" uint8_t *fb_png_from_dib(const uint8_t *dib, size_t size, size_t *out) {
    if (size < sizeof(BITMAPINFOHEADER) || size > UINT32_MAX - 14) return nullptr;
    BITMAPINFOHEADER head;
    memcpy(&head, dib, sizeof head);
    if (head.biSize < sizeof head || head.biSize > size || head.biClrUsed > 256) return nullptr;
    uint32_t colors = head.biClrUsed ? head.biClrUsed : head.biBitCount <= 8 ? 1u << head.biBitCount : 0;
    uint32_t offset = 14 + head.biSize + colors * 4 + (head.biSize == sizeof head && head.biCompression == BI_BITFIELDS ? 12 : 0);
    if (offset >= size + 14) return nullptr;
    Bytes file = {};
    uint32_t total = static_cast<uint32_t>(size + 14);
    uint8_t prefix[14] = { 'B', 'M' };
    memcpy(prefix + 2, &total, 4);
    memcpy(prefix + 10, &offset, 4);
    uint8_t *png = nullptr;
    if (append(&file, prefix, 14) && append(&file, dib, size)) {
        Apartment com;
        Com<IWICImagingFactory> wic;
        Com<IWICStream> stream;
        Com<IWICBitmapDecoder> decoder;
        Com<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        if (make_factory(wic.out()) && open_stream(wic.p, file.data, file.size, stream) &&
            SUCCEEDED(wic->CreateDecoder(GUID_ContainerFormatBmp, nullptr, decoder.out())) &&
            SUCCEEDED(decoder->Initialize(stream.p, WICDecodeMetadataCacheOnDemand)) && SUCCEEDED(decoder->GetFrame(0, frame.out())) &&
            SUCCEEDED(frame->GetSize(&w, &h)) && valid_size(w, h)) png = encode_png(wic.p, frame.p, out);
    }
    release(&file);
    return png;
}

extern "C" uint8_t *fb_dib_from_png(const uint8_t *png, size_t size, size_t *out) {
    Apartment com;
    Picture p = {};
    p.input = { const_cast<uint8_t *>(png), size, size };
    if (!decode(&p)) return nullptr;
    size_t row = static_cast<size_t>(p.result.w) * 4, pixels = row * p.result.h;
    uint8_t *dib = static_cast<uint8_t *>(malloc(sizeof(BITMAPINFOHEADER) + pixels));
    if (dib) {
        BITMAPINFOHEADER head = {};
        head.biSize = sizeof head;
        head.biWidth = static_cast<LONG>(p.result.w);
        head.biHeight = static_cast<LONG>(p.result.h);
        head.biPlanes = 1;
        head.biBitCount = 32;
        head.biSizeImage = static_cast<DWORD>(pixels);
        memcpy(dib, &head, sizeof head);
        // Many programs ignore alpha here, so flatten onto white.
        for (uint32_t y = 0; y < p.result.h; y++) {
            const uint8_t *from = p.result.rgba + row * (p.result.h - 1 - y);
            uint8_t *to = dib + sizeof head + row * y;
            for (size_t x = 0; x < row; x += 4) {
                unsigned a = from[x + 3];
                for (int c = 0; c < 3; c++) to[x + c] = static_cast<uint8_t>((from[x + 2 - c] * a + 255 * (255 - a) + 127) / 255);
                to[x + 3] = 255;
            }
        }
        *out = sizeof head + pixels;
    }
    free(p.result.rgba);
    return dib;
}
