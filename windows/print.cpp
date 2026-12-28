// Print an exported PDF with the Windows print dialog and its page preview.
// Windows.Data.Pdf draws the pages through Direct2D, so text stays sharp at
// any printer resolution and no PDF reader has to be installed. The classic
// dialog remains for systems where the preview dialog cannot open.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <ole2.h>
#include <commdlg.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <documentsource.h>
#include <documenttarget.h>
#include <printmanagerinterop.h>
#include <printpreview.h>
#include <roapi.h>
#include <shcore.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <windows.data.pdf.h>
#include <windows.data.pdf.interop.h>
#include <windows.graphics.printing.h>
#include <windows.storage.streams.h>
#include <winstring.h>
#include <wrl/event.h>
#include <wrl/ftm.h>
#include <wrl/implements.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

using namespace ABI::Windows::Data::Pdf;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Graphics::Printing;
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

#ifdef PRINT_TRACE
#include <stdio.h>
#define TRACE(...) (fprintf(stderr, __VA_ARGS__), fflush(stderr))
#else
#define TRACE(...) (void)0
#endif

// ---------------------------------------------------------------------------
// The document behind the preview dialog. Windows calls it on its own threads.
static const UINT32 no_page = 0xffffffff;

struct Pages {
    CRITICAL_SECTION lock;
    IPdfDocument *pdf;
    UINT32 count;
    Hold<ID3D11Device> d3d;
    Hold<ID2D1Factory1> factory;
    Hold<ID2D1Device> device;
    Hold<ID2D1DeviceContext> context;
    Hold<IWICImagingFactory> wic;
    Hold<IPdfRendererNative> renderer;

    explicit Pages(IPdfDocument *document, UINT32 pages) : pdf(document), count(pages) { InitializeCriticalSection(&lock); }
    ~Pages() { DeleteCriticalSection(&lock); }

    bool open() {
        Hold<IDXGIDevice> dxgi;
        const D3D_DRIVER_TYPE types[] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };
        HRESULT hr = E_FAIL;
        for (int i = 0; i < 2 && FAILED(hr); i++)
            hr = D3D11CreateDevice(nullptr, types[i], nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, d3d.out(), nullptr, nullptr);
        HMODULE library = LoadLibraryExW(L"Windows.Data.Pdf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        PFN_PDF_CREATE_RENDERER create = library ? reinterpret_cast<PFN_PDF_CREATE_RENDERER>(reinterpret_cast<void *>(GetProcAddress(library, "PdfCreateRenderer"))) : nullptr;
        return SUCCEEDED(hr) && create && SUCCEEDED(d3d->QueryInterface(IID_PPV_ARGS(dxgi.out()))) &&
            SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, factory.out())) &&
            SUCCEEDED(factory->CreateDevice(dxgi.p, device.out())) &&
            SUCCEEDED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, context.out())) &&
            SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.out()))) &&
            SUCCEEDED(create(dxgi.p, renderer.out()));
    }

    // Fit a page to the sheet. The exported page already has its margins.
    HRESULT draw(UINT32 index, float width, float height) {
        Hold<IPdfPage> page;
        Size size;
        HRESULT hr = pdf->GetPage(index, page.out());
        if (SUCCEEDED(hr)) hr = page->get_Size(&size);
        if (FAILED(hr) || size.Width <= 0 || size.Height <= 0) return FAILED(hr) ? hr : E_FAIL;
        float scale = width / size.Width < height / size.Height ? width / size.Width : height / size.Height;
        context->BeginDraw();
        context->Clear(D2D1::ColorF(D2D1::ColorF::White));
        context->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) *
            D2D1::Matrix3x2F::Translation((width - size.Width * scale) / 2, (height - size.Height * scale) / 2));
        PDF_RENDER_PARAMS how = PdfRenderParams();
        how.IgnoreHighContrast = TRUE;
        hr = renderer->RenderPageToDeviceContext(page.p, context.p, &how);
        context->SetTransform(D2D1::Matrix3x2F::Identity());
        HRESULT end = context->EndDraw();
        return FAILED(hr) ? hr : end;
    }

    HRESULT preview(IPrintPreviewDxgiPackageTarget *target, UINT32 number, UINT32 index, Size sheet, float width) {
        // The dialog asks in unscaled units and can zoom in, so draw larger
        // than requested. Stay within a sensible texture for big sheets.
        float dpi = width > 0 && sheet.Width > 0 ? 3 * 96.0f * width / sheet.Width : 192.0f;
        float side = sheet.Width > sheet.Height ? sheet.Width : sheet.Height, most = 4096.0f * 96 / side;
        dpi = dpi < 144 ? 144 : dpi > 288 ? 288 : dpi;
        if (dpi > most) dpi = most;
        D3D11_TEXTURE2D_DESC shape = {};
        shape.Width = static_cast<UINT>(ceilf(sheet.Width * dpi / 96));
        shape.Height = static_cast<UINT>(ceilf(sheet.Height * dpi / 96));
        shape.MipLevels = shape.ArraySize = shape.SampleDesc.Count = 1;
        shape.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        shape.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        Hold<ID3D11Texture2D> texture;
        Hold<IDXGISurface> surface;
        Hold<ID2D1Bitmap1> bitmap;
        EnterCriticalSection(&lock);
        HRESULT hr = d3d->CreateTexture2D(&shape, nullptr, texture.out());
        if (SUCCEEDED(hr)) hr = texture->QueryInterface(IID_PPV_ARGS(surface.out()));
        D2D1_BITMAP_PROPERTIES1 kind = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
        if (SUCCEEDED(hr)) hr = context->CreateBitmapFromDxgiSurface(surface.p, &kind, bitmap.out());
        if (SUCCEEDED(hr)) {
            context->SetTarget(bitmap.p);
            context->SetDpi(dpi, dpi);
            hr = draw(index, sheet.Width, sheet.Height);
            context->SetTarget(nullptr);
        }
        if (SUCCEEDED(hr)) hr = target->DrawPage(number, surface.p, dpi, dpi);
        LeaveCriticalSection(&lock);
        return hr;
    }

    HRESULT print(IPrintDocumentPackageTarget *target, const UINT32 *chosen, UINT32 total, IPrintTaskOptionsCore *options) {
        Hold<ID2D1PrintControl> control;
        D2D1_PRINT_CONTROL_PROPERTIES how = { D2D1_PRINT_FONT_SUBSET_MODE_DEFAULT, 300, D2D1_COLOR_SPACE_SRGB };
        EnterCriticalSection(&lock);
        HRESULT hr = device->CreatePrintControl(wic.p, target, &how, control.out());
        for (UINT32 i = 0; SUCCEEDED(hr) && i < total; i++) {
            Size sheet = sheet_size(options, i + 1);
            Hold<ID2D1CommandList> commands;
            hr = context->CreateCommandList(commands.out());
            if (FAILED(hr)) break;
            context->SetTarget(commands.p);
            context->SetDpi(96, 96);
            hr = draw(chosen[i], sheet.Width, sheet.Height);
            context->SetTarget(nullptr);
            if (SUCCEEDED(hr)) hr = commands->Close();
            if (SUCCEEDED(hr)) hr = control->AddPage(commands.p, D2D1::SizeF(sheet.Width, sheet.Height), nullptr);
        }
        if (control.p) { HRESULT end = control->Close(); if (SUCCEEDED(hr)) hr = end; }
        LeaveCriticalSection(&lock);
        return hr;
    }

    static Size sheet_size(IPrintTaskOptionsCore *options, UINT32 number) {
        PrintPageDescription sheet = {};
        if (options && SUCCEEDED(options->GetPageDescription(number, &sheet)) && sheet.PageSize.Width > 0 && sheet.PageSize.Height > 0) return sheet.PageSize;
        return { 793.7f, 1122.5f }; // A4 in units of 1/96 inch
    }
};

// Turn a page range from the dialog into page indices. Null means all pages.
static UINT32 *choose_pages(IInspectable *options, UINT32 count, UINT32 *total) {
    UINT32 *list = static_cast<UINT32 *>(malloc(sizeof(UINT32) * (count + 1)));
    *total = 0;
    if (!list) return nullptr;
    Hold<IPrintTaskOptions2> more;
    Hold<ABI::Windows::Foundation::Collections::IVector<PrintPageRange *>> ranges;
    UINT32 size = 0;
    if (options && SUCCEEDED(options->QueryInterface(IID_PPV_ARGS(more.out()))) && SUCCEEDED(more->get_CustomPageRanges(ranges.out())) && ranges.p) ranges->get_Size(&size);
    for (UINT32 page = 1; page <= count; page++) {
        bool wanted = !size;
        for (UINT32 i = 0; i < size && !wanted; i++) {
            Hold<IPrintPageRange> range;
            INT32 first = 0, last = 0;
            wanted = SUCCEEDED(ranges->GetAt(i, range.out())) && SUCCEEDED(range->get_FirstPageNumber(&first)) &&
                SUCCEEDED(range->get_LastPageNumber(&last)) && static_cast<INT32>(page) >= first && static_cast<INT32>(page) <= last;
        }
        if (wanted) list[(*total)++] = page - 1;
    }
    if (!*total) for (UINT32 page = 0; page < count; page++) list[(*total)++] = page;
    return list;
}

class Source : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRtClassicComMix>,
    IPrintDocumentSource, Microsoft::WRL::CloakedIid<IPrintDocumentPageSource>, Microsoft::WRL::CloakedIid<IPrintPreviewPageCollection>,
    Microsoft::WRL::FtmBase> {
    InspectableClass(L"Windows.Graphics.Printing.IPrintDocumentSource", BaseTrust);
    Pages *pages;
    SRWLOCK lock = SRWLOCK_INIT;
    Hold<IPrintPreviewDxgiPackageTarget> target;
    UINT32 *chosen = nullptr;
    UINT32 total = 0;
    Size sheet = { 793.7f, 1122.5f };
public:
    explicit Source(Pages *document) : pages(document) {}
    ~Source() { free(chosen); }
    // The dialog can outlive its answer. Never touch the pages after that.
    void detach() { AcquireSRWLockExclusive(&lock); pages = nullptr; ReleaseSRWLockExclusive(&lock); }

    HRESULT STDMETHODCALLTYPE GetPreviewPageCollection(IPrintDocumentPackageTarget *package, IPrintPreviewPageCollection **out) override {
        AcquireSRWLockExclusive(&lock);
        HRESULT hr = package->GetPackageTarget(ID_PREVIEWPACKAGETARGET_DXGI, IID_PPV_ARGS(target.out()));
        ReleaseSRWLockExclusive(&lock);
        return SUCCEEDED(hr) ? QueryInterface(IID_PPV_ARGS(out)) : hr;
    }
    HRESULT STDMETHODCALLTYPE Paginate(UINT32, IInspectable *settings) override {
        TRACE("paginate\n");
        Hold<IPrintTaskOptionsCore> options;
        settings->QueryInterface(IID_PPV_ARGS(options.out()));
        AcquireSRWLockExclusive(&lock);
        HRESULT hr = pages && target.p ? S_OK : E_ABORT;
        if (SUCCEEDED(hr)) {
            free(chosen);
            chosen = choose_pages(settings, pages->count, &total);
            sheet = Pages::sheet_size(options.p, 1);
            hr = chosen ? target->SetJobPageCount(FinalPageCount, total) : E_OUTOFMEMORY;
        }
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE MakePage(UINT32 number, FLOAT width, FLOAT) override {
        if (number == no_page) number = 1;
        TRACE("page %u %.0f\n", number, width);
        AcquireSRWLockShared(&lock);
        HRESULT hr = pages && target.p && chosen && number >= 1 && number <= total ?
            pages->preview(target.p, number, chosen[number - 1], sheet, width) : E_ABORT;
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE MakeDocument(IInspectable *settings, IPrintDocumentPackageTarget *package) override {
        TRACE("document\n");
        Hold<IPrintTaskOptionsCore> options;
        settings->QueryInterface(IID_PPV_ARGS(options.out()));
        AcquireSRWLockShared(&lock);
        HRESULT hr = E_ABORT;
        if (pages) {
            UINT32 count = 0, *list = choose_pages(settings, pages->count, &count);
            hr = list ? pages->print(package, list, count, options.p) : E_OUTOFMEMORY;
            free(list);
        }
        ReleaseSRWLockShared(&lock);
        return hr;
    }
};

// Keep the app's windows painted and responsive to Windows while the dialog
// is open, but leave typing and clicks for the dialog.
static bool pump_until(HANDLE done, DWORD ms) {
    ULONGLONG end = ms == INFINITE ? ULLONG_MAX : GetTickCount64() + ms;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now >= end) return false;
        DWORD left = ms == INFINITE ? INFINITE : static_cast<DWORD>(end - now);
        DWORD woke = MsgWaitForMultipleObjectsEx(1, &done, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (woke == WAIT_OBJECT_0) return true;
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) { PostQuitMessage(static_cast<int>(message.wParam)); return false; }
            bool input = (message.message >= WM_KEYFIRST && message.message <= WM_KEYLAST) || (message.message >= WM_MOUSEFIRST && message.message <= WM_MOUSELAST);
            if (!input) DispatchMessageW(&message);
        }
    }
}

// The same results as fb_desktop_print, with zero for "use the classic dialog".
static uint64_t modern_print(HWND owner, IPdfDocument *pdf, UINT32 count, const wchar_t *title) {
    using Microsoft::WRL::Callback;
    using Microsoft::WRL::Make;
    typedef __FITypedEventHandler_2_Windows__CGraphics__CPrinting__CPrintManager_Windows__CGraphics__CPrinting__CPrintTaskRequestedEventArgs Requested;
    typedef __FITypedEventHandler_2_Windows__CGraphics__CPrinting__CPrintTask_Windows__CGraphics__CPrinting__CPrintTaskCompletedEventArgs Completed;
    Hold<IPrintManagerInterop> interop;
    Hold<IPrintManager> manager;
    if (!owner || !factory(L"Windows.Graphics.Printing.PrintManager", interop.out()) ||
        FAILED(interop->GetForWindow(owner, IID_PPV_ARGS(manager.out())))) return 0;
    Pages pages(pdf, count);
    if (!pages.open()) return 0;
    auto source = Make<Source>(&pages);
    // Shared with callbacks that can run after this function returns.
    struct State { HANDLE done; volatile LONG result, requested; LONG refs; };
    State *state = static_cast<State *>(calloc(1, sizeof(State)));
    if (!source || !state || !(state->done = CreateEventW(nullptr, TRUE, FALSE, nullptr))) { free(state); return 0; }

    HSTRING name = nullptr;
    WindowsCreateString(title, static_cast<UINT32>(wcslen(title)), &name);
    EventRegistrationToken token = {};
    auto requested = Callback<Microsoft::WRL::Implements<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Requested, Microsoft::WRL::FtmBase>>(
        [state, name, source](IPrintManager *, IPrintTaskRequestedEventArgs *args) -> HRESULT {
            Hold<IPrintTaskRequest> request;
            Hold<IPrintTask> task;
            HRESULT hr = args->get_Request(request.out());
            auto supply = Callback<Microsoft::WRL::Implements<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IPrintTaskSourceRequestedHandler, Microsoft::WRL::FtmBase>>(
                [source](IPrintTaskSourceRequestedArgs *wanted) -> HRESULT { return wanted->SetSource(source.Get()); });
            if (SUCCEEDED(hr)) hr = request->CreatePrintTask(name, supply.Get(), task.out());
            if (FAILED(hr)) return hr;
            InterlockedExchange(&state->requested, 1);
            Hold<IPrintTaskOptionsCore> options;
            Hold<IPrintTaskOptions2> more;
            Hold<IPrintPageRangeOptions> ranges;
            if (SUCCEEDED(task->get_Options(reinterpret_cast<IPrintTaskOptionsCore **>(options.out()))) &&
                SUCCEEDED(options->QueryInterface(IID_PPV_ARGS(more.out()))) && SUCCEEDED(more->get_PageRangeOptions(ranges.out()))) {
                ranges->put_AllowAllPages(TRUE);
                ranges->put_AllowCustomSetOfPages(TRUE);
                // Windows leaves the page range out unless an app lists it.
                Hold<IPrintTaskOptionsCoreUIConfiguration> layout;
                Hold<IStandardPrintTaskOptionsStatic3> standard;
                Hold<ABI::Windows::Foundation::Collections::IVector<HSTRING>> shown;
                HSTRING id = nullptr;
                if (SUCCEEDED(options->QueryInterface(IID_PPV_ARGS(layout.out()))) && SUCCEEDED(layout->get_DisplayedOptions(shown.out())) &&
                    factory(L"Windows.Graphics.Printing.StandardPrintTaskOptions", standard.out()) && SUCCEEDED(standard->get_CustomPageRanges(&id))) {
                    UINT32 at = 0;
                    boolean there = FALSE;
                    if (SUCCEEDED(shown->IndexOf(id, &at, &there)) && !there) shown->InsertAt(0, id);
                    WindowsDeleteString(id);
                }
            }
            EventRegistrationToken ignored;
            auto completed = Callback<Microsoft::WRL::Implements<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Completed, Microsoft::WRL::FtmBase>>(
                [state](IPrintTask *, IPrintTaskCompletedEventArgs *how) -> HRESULT {
                    PrintTaskCompletion end = PrintTaskCompletion_Failed;
                    how->get_Completion(&end);
                    TRACE("completed %d\n", end);
                    InterlockedExchange(&state->result, end == PrintTaskCompletion_Submitted ? 1 : end == PrintTaskCompletion_Failed ? 3 : 2);
                    SetEvent(state->done);
                    return S_OK;
                });
            return task->add_Completed(completed.Get(), &ignored);
        });
    uint64_t result = 0;
    Hold<IAsyncOperation<bool>> show;
    HRESULT hr = manager->add_PrintTaskRequested(requested.Get(), &token);
    if (SUCCEEDED(hr)) {
        hr = interop->ShowPrintUIForWindowAsync(owner, IID_PPV_ARGS(show.out()));
        TRACE("show %08lx\n", hr);
        // Without a task the dialog never opened, so fall back quickly.
        for (int i = 0; SUCCEEDED(hr) && i < 50 && !state->requested; i++) pump_until(state->done, 100);
        if (SUCCEEDED(hr) && state->requested) result = pump_until(state->done, INFINITE) ? static_cast<uint64_t>(state->result) : 2;
        manager->remove_PrintTaskRequested(token);
    }
    source->detach();
    // A dialog that is still closing may hold the callbacks. Its small state
    // is deliberately kept for the rest of the process.
    return result;
}

// The active window, or this thread's topmost one while another app is in front.
static HWND own_window() {
    HWND found = GetActiveWindow();
    if (!found) EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM out) -> BOOL {
        if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER)) return TRUE;
        *reinterpret_cast<HWND *>(out) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}

static UINT_PTR CALLBACK keep_dialog(HWND, UINT, WPARAM, LPARAM) { return 0; }

// 0 is unavailable, 1 printed, 2 cancelled and 3 failed.
extern "C" uint64_t fb_desktop_print(const uint8_t *path, uint64_t len, const uint8_t *title, uint64_t title_len) {
    // Windows.Data.Pdf keeps state for this thread. Leaving the apartment
    // after a job makes the next PDF load wait forever.
    static bool ready;
    if (!ready) ready = SUCCEEDED(RoInitialize(RO_INIT_SINGLETHREADED));
    wchar_t *file = wide(path, len), *label = wide(title, title_len);
    for (wchar_t *p = file; p && *p; p++) if (*p == L'/') *p = L'\\';
    // The dialog adds its own "Print". Only name the document.
    const wchar_t *dot = label ? wcsstr(label, L"\u2022 ") : nullptr, *job = dot ? dot + 2 : label ? label : L"FullBleed";
    uint64_t result = 0;
    {
        Hold<IPdfDocument> document;
        Hold<IWICImagingFactory> wic;
        UINT32 count = 0;
        if (file && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.out()))) &&
            open_pdf(file, document.out()) && SUCCEEDED(document->get_PageCount(&count)) && count) {
            result = modern_print(own_window(), document.p, count, job);
        }
        if (!result && count) {
            PRINTDLGW dialog = {};
            dialog.lStructSize = sizeof dialog;
            dialog.hwndOwner = own_window();
            dialog.Flags = PD_RETURNDC | PD_NOSELECTION | PD_USEDEVMODECOPIESANDCOLLATE | PD_ENABLEPRINTHOOK;
            // A hook keeps this dialog in our own process on every version.
            dialog.lpfnPrintHook = keep_dialog;
            dialog.nFromPage = dialog.nMinPage = 1;
            dialog.nToPage = dialog.nMaxPage = static_cast<WORD>(count < 65535 ? count : 65535);
            dialog.nCopies = 1;
            result = PrintDlgW(&dialog) ? 1 : CommDlgExtendedError() ? 3 : 2;
            if (result == 1 && !dialog.hDC) result = 3;
            if (result == 1) {
                DOCINFOW info = {};
                info.cbSize = sizeof info;
                info.lpszDocName = job;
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
    return result;
}
