// Print an exported PDF through the standard Windows dialog. Windows.Data.Pdf
// rasterizes the pages, so no PDF reader has to be installed.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <ole2.h>
#include <commdlg.h>
#include <d2d1.h>
#include <roapi.h>
#include <shcore.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <windows.data.pdf.h>
#include <windows.storage.streams.h>
#include <winstring.h>
#include <stdint.h>
#include <stdlib.h>

using namespace ABI::Windows::Data::Pdf;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Storage::Streams;

template <class T> struct Hold {
    T *p = nullptr;
    ~Hold() { if (p) p->Release(); }
    T *operator->() const { return p; }
    T **out() { if (p) { p->Release(); p = nullptr; } return &p; }
};

// Windows reads our stream back on this thread while an operation runs. Let
// those COM calls through, but leave input alone until the work is done.
template <class T> static bool wait(T *operation) {
    Hold<IAsyncInfo> info;
    if (!operation || FAILED(operation->QueryInterface(IID_PPV_ARGS(info.out())))) return false;
    AsyncStatus status = Started;
    HANDLE idle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!idle) return false;
    for (ULONGLONG end = GetTickCount64() + 60000; SUCCEEDED(info->get_Status(&status)) && status == Started && GetTickCount64() < end;) {
        DWORD index;
        CoWaitForMultipleHandles(COWAIT_DISPATCH_CALLS, 5, 1, &idle, &index);
    }
    CloseHandle(idle);
    return status == Completed;
}

template <class T> static bool factory(const wchar_t *name, T **out) {
    HSTRING_HEADER header;
    HSTRING text;
    return SUCCEEDED(WindowsCreateStringReference(name, static_cast<UINT32>(wcslen(name)), &header, &text)) &&
        SUCCEEDED(RoGetActivationFactory(text, IID_PPV_ARGS(out)));
}

static bool print_page(HDC dc, IWICImagingFactory *wic, IPdfPage *page) {
    int width = GetDeviceCaps(dc, PHYSICALWIDTH), height = GetDeviceCaps(dc, PHYSICALHEIGHT);
    int left = GetDeviceCaps(dc, PHYSICALOFFSETX), top = GetDeviceCaps(dc, PHYSICALOFFSETY);
    Size size;
    if (width < 1 || height < 1 || FAILED(page->get_Size(&size)) || size.Width <= 0 || size.Height <= 0) return false;
    // Fit the sheet. The margins are already part of the exported page.
    double scale = width / size.Width < height / size.Height ? width / size.Width : height / size.Height;
    int w = static_cast<int>(size.Width * scale), h = static_cast<int>(size.Height * scale);
    double detail = w > 5000 || h > 5000 ? 5000.0 / (w > h ? w : h) : 1;
    HSTRING_HEADER header;
    HSTRING name;
    Hold<IInspectable> instance;
    Hold<IPdfPageRenderOptions> options;
    static const wchar_t type[] = L"Windows.Data.Pdf.PdfPageRenderOptions";
    if (FAILED(WindowsCreateStringReference(type, ARRAYSIZE(type) - 1, &header, &name)) || FAILED(RoActivateInstance(name, instance.out())) ||
        FAILED(instance->QueryInterface(IID_PPV_ARGS(options.out())))) return false;
    options->put_DestinationWidth(static_cast<UINT32>(w * detail));
    options->put_DestinationHeight(static_cast<UINT32>(h * detail));
    Hold<IStream> stream;
    Hold<IRandomAccessStream> random;
    Hold<IAsyncAction> render;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.out())) ||
        FAILED(CreateRandomAccessStreamOverStream(stream.p, BSOS_DEFAULT, IID_PPV_ARGS(random.out()))) ||
        FAILED(page->RenderWithOptionsToStreamAsync(random.p, options.p, render.out())) || !wait(render.p)) return false;
    Hold<IWICBitmapDecoder> decoder;
    Hold<IWICBitmapFrameDecode> frame;
    Hold<IWICFormatConverter> convert;
    UINT pw = 0, ph = 0;
    if (FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr)) || FAILED(wic->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand, decoder.out())) ||
        FAILED(decoder->GetFrame(0, frame.out())) || FAILED(wic->CreateFormatConverter(convert.out())) ||
        FAILED(convert->Initialize(frame.p, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
        FAILED(convert->GetSize(&pw, &ph)) || !pw || !ph) return false;
    UINT row = (pw * 3 + 3) & ~3u;
    uint8_t *pixels = static_cast<uint8_t *>(malloc(static_cast<size_t>(row) * ph));
    if (!pixels) return false;
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof info.bmiHeader;
    info.bmiHeader.biWidth = static_cast<LONG>(pw);
    info.bmiHeader.biHeight = -static_cast<LONG>(ph);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 24;
    bool ok = SUCCEEDED(convert->CopyPixels(nullptr, row, row * ph, pixels));
    if (ok) {
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        ok = StretchDIBits(dc, (width - w) / 2 - left, (height - h) / 2 - top, w, h, 0, 0, static_cast<int>(pw), static_cast<int>(ph),
            pixels, &info, DIB_RGB_COLORS, SRCCOPY) != 0;
    }
    free(pixels);
    return ok;
}

static bool open_pdf(const wchar_t *path, IPdfDocument **document) {
    Hold<IStream> stream;
    Hold<IRandomAccessStream> random;
    Hold<IPdfDocumentStatics> statics;
    Hold<IAsyncOperation<PdfDocument *>> load;
    return SUCCEEDED(SHCreateStreamOnFileEx(path, STGM_READ | STGM_SHARE_DENY_WRITE, 0, FALSE, nullptr, stream.out())) &&
        SUCCEEDED(CreateRandomAccessStreamOverStream(stream.p, BSOS_DEFAULT, IID_PPV_ARGS(random.out()))) &&
        factory(L"Windows.Data.Pdf.PdfDocument", statics.out()) &&
        SUCCEEDED(statics->LoadFromStreamAsync(random.p, load.out())) && wait(load.p) && SUCCEEDED(load->GetResults(document));
}

static wchar_t *wide(const uint8_t *s, uint64_t len) {
    int n = len && len < 65536 ? MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(s), static_cast<int>(len), nullptr, 0) : 0;
    wchar_t *w = n ? static_cast<wchar_t *>(malloc((static_cast<size_t>(n) + 1) * sizeof(wchar_t))) : nullptr;
    if (w) { MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(s), static_cast<int>(len), w, n); w[n] = 0; }
    return w;
}

// Windows 11 moves plain print dialogs to a helper process, where ours never
// appeared. A hook keeps the standard dialog in this process on every version.
static UINT_PTR CALLBACK keep_dialog(HWND, UINT, WPARAM, LPARAM) { return 0; }

// 0 is unavailable, 1 printed, 2 cancelled and 3 failed.
extern "C" uint64_t fb_desktop_print(const uint8_t *path, uint64_t len, const uint8_t *title, uint64_t title_len) {
    HRESULT com = RoInitialize(RO_INIT_SINGLETHREADED);
    wchar_t *file = wide(path, len), *label = wide(title, title_len);
    for (wchar_t *p = file; p && *p; p++) if (*p == L'/') *p = L'\\';
    uint64_t result = 0;
    {
        Hold<IPdfDocument> document;
        Hold<IWICImagingFactory> wic;
        UINT32 count = 0;
        if (file && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.out()))) &&
            open_pdf(file, document.out()) && SUCCEEDED(document->get_PageCount(&count)) && count) {
            PRINTDLGW dialog = {};
            dialog.lStructSize = sizeof dialog;
            dialog.hwndOwner = GetActiveWindow();
            dialog.Flags = PD_RETURNDC | PD_NOSELECTION | PD_USEDEVMODECOPIESANDCOLLATE | PD_ENABLEPRINTHOOK;
            dialog.lpfnPrintHook = keep_dialog;
            dialog.nFromPage = dialog.nMinPage = 1;
            dialog.nToPage = dialog.nMaxPage = static_cast<WORD>(count < 65535 ? count : 65535);
            dialog.nCopies = 1;
            result = PrintDlgW(&dialog) ? 1 : CommDlgExtendedError() ? 3 : 2;
            if (result == 1 && !dialog.hDC) result = 3;
            if (result == 1) {
                DOCINFOW info = {};
                info.cbSize = sizeof info;
                info.lpszDocName = label ? label : L"FullBleed";
                bool all = !(dialog.Flags & PD_PAGENUMS), ok = StartDocW(dialog.hDC, &info) > 0, started = ok;
                for (UINT32 i = 1; ok && i <= count; i++) {
                    bool chosen = all || (i >= dialog.nFromPage && i <= dialog.nToPage);
                    Hold<IPdfPage> page;
                    if (chosen) ok = SUCCEEDED(document->GetPage(i - 1, page.out())) && StartPage(dialog.hDC) > 0 &&
                        print_page(dialog.hDC, wic.p, page.p) && EndPage(dialog.hDC) > 0;
                }
                if (ok) ok = EndDoc(dialog.hDC) > 0;
                else if (started) AbortDoc(dialog.hDC);
                if (!ok) result = GetLastError() == ERROR_CANCELLED ? 2 : 3;
            }
            if (dialog.hDC) DeleteDC(dialog.hDC);
            if (dialog.hDevMode) GlobalFree(dialog.hDevMode);
            if (dialog.hDevNames) GlobalFree(dialog.hDevNames);
        }
    }
    free(file);
    free(label);
    if (SUCCEEDED(com)) RoUninitialize();
    return result;
}
