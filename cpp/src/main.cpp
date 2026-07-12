#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <propidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shobjidl.h>

#include "sky_extractor/core.hpp"
#include "sky_extractor/version.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kWindowClass[] = L"SkyPackExtractorWindow";
constexpr wchar_t kPreviewClass[] = L"SkyPackExtractorPreview";
constexpr UINT kProcessEvents = WM_APP + 1;
constexpr UINT_PTR kSmokeTimer = 9001;
constexpr std::size_t kUiBatchSize = 24;

enum ControlId : int {
    IdInputEdit = 100,
    IdInputBrowse,
    IdOutputEdit,
    IdOutputBrowse,
    IdIncludeZips,
    IdIncludeFolders,
    IdScan,
    IdCancel,
    IdOpenOutput,
    IdResults,
    IdLayers,
};

std::wstring ControlText(HWND control) {
    const int length = GetWindowTextLengthW(control);
    std::wstring value(static_cast<std::size_t>(length) + 1, L'\0');
    GetWindowTextW(control, value.data(), length + 1);
    value.resize(static_cast<std::size_t>(length));
    return value;
}

std::wstring TimePrefix() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t buffer[24]{};
    swprintf_s(buffer, L"[%02u:%02u:%02u] ", time.wHour, time.wMinute, time.wSecond);
    return buffer;
}

std::size_t IssueCount(const sky::PackResult& pack) {
    return std::count_if(pack.issues.begin(), pack.issues.end(), [](const auto& issue) {
        return issue.severity != sky::Severity::Info;
    });
}

class App;

LRESULT CALLBACK PreviewWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

struct UiEvent {
    enum class Type { Progress, Pack, Finished, Failed };
    Type type = Type::Progress;
    sky::ProgressEvent progress;
    std::shared_ptr<sky::PackResult> pack;
    std::shared_ptr<sky::ScanResult> result;
    std::wstring error;
};

class App {
public:
    explicit App(HINSTANCE instance, bool smokeTest)
        : instance_(instance), smokeTest_(smokeTest) {}

    ~App() {
        windowAlive_.store(false, std::memory_order_relaxed);
        if (cancelToken_) {
            cancelToken_->Cancel();
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        previewImage_.reset();
        if (fontNormal_) DeleteObject(fontNormal_);
        if (fontBold_) DeleteObject(fontBold_);
        if (fontTitle_) DeleteObject(fontTitle_);
        if (backgroundBrush_) DeleteObject(backgroundBrush_);
    }

    bool Create() {
        WNDCLASSEXW previewClass{sizeof(previewClass)};
        previewClass.lpfnWndProc = PreviewWindowProc;
        previewClass.hInstance = instance_;
        previewClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        previewClass.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        previewClass.lpszClassName = kPreviewClass;
        if (!RegisterClassExW(&previewClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }

        backgroundBrush_ = CreateSolidBrush(RGB(244, 246, 248));
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.style = CS_HREDRAW | CS_VREDRAW;
        windowClass.lpfnWndProc = &App::WindowProc;
        windowClass.hInstance = instance_;
        windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hbrBackground = backgroundBrush_;
        windowClass.lpszClassName = kWindowClass;
        windowClass.hIconSm = windowClass.hIcon;
        if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }

        RECT workArea{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        const int workWidth = workArea.right - workArea.left;
        const int workHeight = workArea.bottom - workArea.top;
        const int initialWidth = std::min(1480, std::max(1080, workWidth - 40));
        const int initialHeight = std::min(920, std::max(700, workHeight - 40));
        const int initialX = workArea.left + (workWidth - initialWidth) / 2;
        const int initialY = workArea.top + (workHeight - initialHeight) / 2;

        window_ = CreateWindowExW(
            0,
            kWindowClass,
            L"SkyPack Extractor",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            initialX,
            initialY,
            initialWidth,
            initialHeight,
            nullptr,
            nullptr,
            instance_,
            this);
        return window_ != nullptr;
    }

    int Run() {
        ShowWindow(window_, smokeTest_ ? SW_HIDE : SW_SHOW);
        UpdateWindow(window_);
        if (smokeTest_) {
            SetTimer(window_, kSmokeTimer, 500, nullptr);
        }

        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    }

    void PaintPreview(HWND window, HDC device) {
        RECT bounds{};
        GetClientRect(window, &bounds);
        Gdiplus::Graphics graphics(device);
        graphics.Clear(Gdiplus::Color(255, 22, 26, 32));

        if (!previewImage_ || previewImage_->GetLastStatus() != Gdiplus::Ok) {
            SetBkMode(device, TRANSPARENT);
            SetTextColor(device, RGB(158, 166, 176));
            SelectObject(device, fontNormal_);
            DrawTextW(
                device,
                previewMessage_.c_str(),
                -1,
                &bounds,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            return;
        }

        const auto imageWidth = previewImage_->GetWidth();
        const auto imageHeight = previewImage_->GetHeight();
        if (imageWidth == 0 || imageHeight == 0) {
            return;
        }
        const int availableWidth = std::max(
            1, static_cast<int>(bounds.right - bounds.left) - Scale(24));
        const int availableHeight = std::max(
            1, static_cast<int>(bounds.bottom - bounds.top) - Scale(24));
        const double fit = std::min(
            static_cast<double>(availableWidth) / imageWidth,
            static_cast<double>(availableHeight) / imageHeight);
        const int drawWidth = std::max(1, static_cast<int>(imageWidth * fit));
        const int drawHeight = std::max(1, static_cast<int>(imageHeight * fit));
        const int x = (bounds.right - drawWidth) / 2;
        const int y = (bounds.bottom - drawHeight) / 2;

        graphics.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        graphics.DrawImage(previewImage_.get(), Gdiplus::Rect(x, y, drawWidth, drawHeight));
        Gdiplus::Pen border(Gdiplus::Color(180, 86, 97, 109), 1.0f);
        graphics.DrawRectangle(&border, x, y, drawWidth, drawHeight);
    }

private:
    static LRESULT CALLBACK WindowProc(
        HWND window,
        UINT message,
        WPARAM wParam,
        LPARAM lParam) {
        App* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            app = static_cast<App*>(create->lpCreateParams);
            app->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        }
        return app ? app->HandleMessage(message, wParam, lParam)
                   : DefWindowProcW(window, message, wParam, lParam);
    }

    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                return OnCreate() ? 0 : -1;
            case WM_SIZE:
                Layout(LOWORD(lParam), HIWORD(lParam));
                return 0;
            case WM_COMMAND:
                OnCommand(LOWORD(wParam), HIWORD(wParam));
                return 0;
            case WM_NOTIFY:
                OnNotify(reinterpret_cast<NMHDR*>(lParam));
                return 0;
            case WM_GETMINMAXINFO: {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                info->ptMinTrackSize = {Scale(1080), Scale(700)};
                return 0;
            }
            case WM_CTLCOLORSTATIC: {
                auto device = reinterpret_cast<HDC>(wParam);
                SetBkMode(device, OPAQUE);
                SetBkColor(device, RGB(244, 246, 248));
                SetTextColor(device, RGB(38, 45, 54));
                return reinterpret_cast<LRESULT>(backgroundBrush_);
            }
            case WM_CTLCOLORBTN: {
                auto device = reinterpret_cast<HDC>(wParam);
                SetBkColor(device, RGB(244, 246, 248));
                SetTextColor(device, RGB(38, 45, 54));
                return reinterpret_cast<LRESULT>(backgroundBrush_);
            }
            case WM_TIMER:
                if (wParam == kSmokeTimer) {
                    KillTimer(window_, kSmokeTimer);
                    const bool healthy = inputEdit_ && outputEdit_ && results_ && preview_;
                    DestroyWindow(window_);
                    PostQuitMessage(healthy ? 0 : 1);
                    return 0;
                }
                break;
            case kProcessEvents:
                DrainEvents();
                return 0;
            case WM_CLOSE:
                OnClose();
                return 0;
            case WM_DESTROY:
                windowAlive_.store(false, std::memory_order_relaxed);
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(window_, message, wParam, lParam);
    }

    bool OnCreate() {
        dpi_ = GetDpiForWindow(window_);
        CreateFonts();

        title_ = MakeControl(0, L"STATIC", L"SkyPack Extractor",
                             SS_LEFT, 0);
        subtitle_ = MakeControl(0, L"STATIC",
                                L"Native Minecraft 1.8.9 custom sky cataloger",
                                SS_LEFT, 0);
        inputLabel_ = MakeControl(0, L"STATIC", L"Input", SS_LEFT, 0);
        inputEdit_ = MakeControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 ES_AUTOHSCROLL | WS_TABSTOP, IdInputEdit);
        inputBrowse_ = MakeControl(0, L"BUTTON", L"Browse...",
                                   BS_PUSHBUTTON | WS_TABSTOP, IdInputBrowse);
        outputLabel_ = MakeControl(0, L"STATIC", L"Output", SS_LEFT, 0);
        outputEdit_ = MakeControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  ES_AUTOHSCROLL | WS_TABSTOP, IdOutputEdit);
        outputBrowse_ = MakeControl(0, L"BUTTON", L"Browse...",
                                    BS_PUSHBUTTON | WS_TABSTOP, IdOutputBrowse);
        includeZips_ = MakeControl(0, L"BUTTON", L"ZIP packs",
                                   BS_AUTOCHECKBOX | WS_TABSTOP, IdIncludeZips);
        includeFolders_ = MakeControl(0, L"BUTTON", L"Unzipped packs",
                                      BS_AUTOCHECKBOX | WS_TABSTOP, IdIncludeFolders);
        SendMessageW(includeZips_, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(includeFolders_, BM_SETCHECK, BST_CHECKED, 0);
        scanButton_ = MakeControl(0, L"BUTTON", L"Scan and extract",
                                  BS_DEFPUSHBUTTON | WS_TABSTOP, IdScan);
        cancelButton_ = MakeControl(0, L"BUTTON", L"Cancel",
                                    BS_PUSHBUTTON | WS_TABSTOP, IdCancel);
        openOutputButton_ = MakeControl(0, L"BUTTON", L"Open output",
                                        BS_PUSHBUTTON | WS_TABSTOP, IdOpenOutput);
        EnableWindow(cancelButton_, FALSE);
        EnableWindow(openOutputButton_, FALSE);

        progress_ = MakeControl(0, PROGRESS_CLASSW, L"", PBS_SMOOTH, 0);
        SendMessageW(progress_, PBM_SETRANGE32, 0, 100);
        status_ = MakeControl(0, L"STATIC", L"Ready", SS_LEFT | SS_ENDELLIPSIS, 0);

        const std::array<const wchar_t*, 5> metricNames = {
            L"Packs: 0", L"Layers: 0", L"Missing: 0", L"Warnings: 0", L"Duplicates: 0",
        };
        for (std::size_t index = 0; index < metrics_.size(); ++index) {
            metrics_[index] = MakeControl(
                WS_EX_CLIENTEDGE, L"STATIC", metricNames[index],
                SS_CENTER | SS_CENTERIMAGE, 0);
        }

        resultsLabel_ = MakeControl(0, L"STATIC", L"Results", SS_LEFT, 0);
        results_ = MakeControl(
            WS_EX_CLIENTEDGE,
            WC_LISTVIEWW,
            L"",
            LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP,
            IdResults);
        ListView_SetExtendedListViewStyle(
            results_,
            LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
        AddResultColumns();

        logLabel_ = MakeControl(0, L"STATIC", L"Progress log", SS_LEFT, 0);
        log_ = MakeControl(
            WS_EX_CLIENTEDGE,
            L"EDIT",
            L"",
            ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
            0);

        layerLabel_ = MakeControl(0, L"STATIC", L"Sky layer", SS_LEFT, 0);
        layers_ = MakeControl(
            0,
            L"COMBOBOX",
            L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            IdLayers);
        previewLabel_ = MakeControl(0, L"STATIC", L"Image preview", SS_LEFT, 0);
        preview_ = CreateWindowExW(
            WS_EX_CLIENTEDGE,
            kPreviewClass,
            L"",
            WS_CHILD | WS_VISIBLE,
            0, 0, 0, 0,
            window_,
            nullptr,
            instance_,
            this);
        settingsLabel_ = MakeControl(0, L"STATIC", L"Parsed settings", SS_LEFT, 0);
        settings_ = MakeControl(
            WS_EX_CLIENTEDGE,
            L"EDIT",
            L"",
            ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
            0);

        ApplyFonts();
        SetPreview({}, L"Select a pack and sky layer");
        RECT client{};
        GetClientRect(window_, &client);
        Layout(client.right, client.bottom);
        SetFocus(inputEdit_);
        return true;
    }

    HWND MakeControl(
        DWORD extendedStyle,
        const wchar_t* className,
        const wchar_t* text,
        DWORD style,
        int id) {
        return CreateWindowExW(
            extendedStyle,
            className,
            text,
            WS_CHILD | WS_VISIBLE | style,
            0, 0, 0, 0,
            window_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            instance_,
            nullptr);
    }

    void CreateFonts() {
        const int normalHeight = -MulDiv(9, static_cast<int>(dpi_), 72);
        const int titleHeight = -MulDiv(20, static_cast<int>(dpi_), 72);
        fontNormal_ = CreateFontW(
            normalHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        fontBold_ = CreateFontW(
            normalHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        fontTitle_ = CreateFontW(
            titleHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    }

    void ApplyFonts() {
        const std::array<HWND, 24> normalControls = {
            subtitle_, inputLabel_, inputEdit_, inputBrowse_, outputLabel_, outputEdit_,
            outputBrowse_, includeZips_, includeFolders_, scanButton_, cancelButton_,
            openOutputButton_, status_, metrics_[0], metrics_[1], metrics_[2], metrics_[3],
            metrics_[4], resultsLabel_, results_, logLabel_, log_, layerLabel_, layers_,
        };
        for (const auto control : normalControls) {
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
        }
        SendMessageW(title_, WM_SETFONT, reinterpret_cast<WPARAM>(fontTitle_), TRUE);
        SendMessageW(resultsLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
        SendMessageW(logLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
        SendMessageW(layerLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
        SendMessageW(previewLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
        SendMessageW(settingsLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
        SendMessageW(settings_, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    }

    void AddResultColumns() {
        struct Column { const wchar_t* label; int width; };
        const std::array<Column, 6> columns = {{
            {L"Pack", 260},
            {L"Type", 76},
            {L"Layers", 70},
            {L"Missing", 72},
            {L"Issues", 66},
            {L"Hash", 130},
        }};
        for (std::size_t index = 0; index < columns.size(); ++index) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
            column.pszText = const_cast<wchar_t*>(columns[index].label);
            column.cx = Scale(columns[index].width);
            column.fmt = index == 0 ? LVCFMT_LEFT : LVCFMT_CENTER;
            ListView_InsertColumn(results_, static_cast<int>(index), &column);
        }
    }

    int Scale(int value) const {
        return MulDiv(value, static_cast<int>(dpi_), 96);
    }

    void Move(HWND control, int x, int y, int width, int height) {
        MoveWindow(control, Scale(x), Scale(y), Scale(width), Scale(height), TRUE);
    }

    void Layout(int pixelWidth, int pixelHeight) {
        if (!inputEdit_) return;
        const int width = MulDiv(pixelWidth, 96, static_cast<int>(dpi_));
        const int height = MulDiv(pixelHeight, 96, static_cast<int>(dpi_));
        const int padding = 18;
        const int labelWidth = 72;
        const int browseWidth = 92;

        Move(title_, padding, 12, width - padding * 2, 34);
        Move(subtitle_, padding, 47, width - padding * 2, 20);
        Move(inputLabel_, padding, 78, labelWidth, 24);
        Move(inputEdit_, padding + labelWidth, 74,
             width - padding * 2 - labelWidth - browseWidth - 8, 27);
        Move(inputBrowse_, width - padding - browseWidth, 73, browseWidth, 29);
        Move(outputLabel_, padding, 115, labelWidth, 24);
        Move(outputEdit_, padding + labelWidth, 111,
             width - padding * 2 - labelWidth - browseWidth - 8, 27);
        Move(outputBrowse_, width - padding - browseWidth, 110, browseWidth, 29);

        Move(includeZips_, padding + labelWidth, 151, 96, 25);
        Move(includeFolders_, padding + labelWidth + 106, 151, 126, 25);
        Move(scanButton_, width - padding - 344, 146, 132, 31);
        Move(cancelButton_, width - padding - 202, 146, 86, 31);
        Move(openOutputButton_, width - padding - 106, 146, 106, 31);
        Move(progress_, padding, 187, width - padding * 2, 12);
        Move(status_, padding, 204, width - padding * 2, 20);

        const int metricGap = 8;
        const int metricWidth = (width - padding * 2 - metricGap * 4) / 5;
        for (std::size_t index = 0; index < metrics_.size(); ++index) {
            Move(metrics_[index],
                 padding + static_cast<int>(index) * (metricWidth + metricGap),
                 230,
                 metricWidth,
                 34);
        }

        const int contentTop = 278;
        const int contentBottom = height - padding;
        const int contentHeight = std::max(300, contentBottom - contentTop);
        const int gap = 14;
        const int rightWidth = std::clamp(width * 34 / 100, 340, 500);
        const int leftWidth = std::max(560, width - padding * 2 - gap - rightWidth);
        const int rightX = padding + leftWidth + gap;
        const int listHeight = std::max(190, contentHeight * 57 / 100);
        const int labelHeight = 22;

        Move(resultsLabel_, padding, contentTop, leftWidth, labelHeight);
        Move(results_, padding, contentTop + labelHeight, leftWidth, listHeight - labelHeight);
        const int logLabelY = contentTop + listHeight + 10;
        Move(logLabel_, padding, logLabelY, leftWidth, labelHeight);
        Move(log_, padding, logLabelY + labelHeight, leftWidth,
             std::max(80, contentBottom - logLabelY - labelHeight));

        Move(layerLabel_, rightX, contentTop, rightWidth, labelHeight);
        Move(layers_, rightX, contentTop + labelHeight, rightWidth, 180);
        const int previewLabelY = contentTop + 58;
        Move(previewLabel_, rightX, previewLabelY, rightWidth, labelHeight);
        const int previewHeight = std::clamp(contentHeight * 42 / 100, 160, 330);
        Move(preview_, rightX, previewLabelY + labelHeight, rightWidth, previewHeight);
        const int settingsLabelY = previewLabelY + labelHeight + previewHeight + 10;
        Move(settingsLabel_, rightX, settingsLabelY, rightWidth, labelHeight);
        Move(settings_, rightX, settingsLabelY + labelHeight, rightWidth,
             std::max(70, contentBottom - settingsLabelY - labelHeight));
    }

    void OnCommand(int id, int notification) {
        if (id == IdInputBrowse && notification == BN_CLICKED) {
            const auto selected = PickFolder(L"Choose resource pack folder");
            if (!selected.empty()) SetWindowTextW(inputEdit_, selected.c_str());
        } else if (id == IdOutputBrowse && notification == BN_CLICKED) {
            const auto selected = PickFolder(L"Choose output folder");
            if (!selected.empty()) SetWindowTextW(outputEdit_, selected.c_str());
        } else if (id == IdScan && notification == BN_CLICKED) {
            StartScan();
        } else if (id == IdCancel && notification == BN_CLICKED) {
            CancelScan();
        } else if (id == IdOpenOutput && notification == BN_CLICKED) {
            OpenOutput();
        } else if (id == IdLayers && notification == CBN_SELCHANGE) {
            ShowSelectedLayer();
        }
    }

    void OnNotify(const NMHDR* header) {
        if (header->hwndFrom != results_ || header->code != LVN_ITEMCHANGED) {
            return;
        }
        const auto* changed = reinterpret_cast<const NMLISTVIEW*>(header);
        if ((changed->uNewState & LVIS_SELECTED) != 0) {
            SelectPack(changed->iItem);
        }
    }

    std::wstring PickFolder(const wchar_t* title) {
        IFileOpenDialog* dialog = nullptr;
        if (FAILED(CoCreateInstance(
                CLSID_FileOpenDialog,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&dialog)))) {
            return {};
        }
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
                           FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT);
        dialog->SetTitle(title);

        std::wstring selected;
        if (SUCCEEDED(dialog->Show(window_))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    selected = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dialog->Release();
        return selected;
    }

    void StartScan() {
        if (scanning_) return;
        const auto input = ControlText(inputEdit_);
        const auto output = ControlText(outputEdit_);
        if (input.empty() || output.empty()) {
            MessageBoxW(
                window_,
                L"Choose both an input folder and an output folder.",
                L"SkyPack Extractor",
                MB_OK | MB_ICONINFORMATION);
            return;
        }

        if (worker_.joinable()) {
            worker_.join();
        }
        packs_.clear();
        finalResult_.reset();
        ListView_DeleteAllItems(results_);
        SendMessageW(layers_, CB_RESETCONTENT, 0, 0);
        SetWindowTextW(settings_, L"");
        SetWindowTextW(log_, L"");
        logLines_.clear();
        selectedPack_ = -1;
        runningSummary_ = {};
        UpdateMetrics(runningSummary_);
        SetPreview({}, L"Waiting for extracted sky images");
        SendMessageW(progress_, PBM_SETRANGE32, 0, 100);
        SendMessageW(progress_, PBM_SETPOS, 0, 0);

        sky::ScanRequest request;
        request.inputPath = input;
        request.outputPath = output;
        request.includeZips = SendMessageW(includeZips_, BM_GETCHECK, 0, 0) == BST_CHECKED;
        request.includeFolders =
            SendMessageW(includeFolders_, BM_GETCHECK, 0, 0) == BST_CHECKED;
        if (!request.includeZips && !request.includeFolders) {
            MessageBoxW(
                window_,
                L"Enable ZIP packs, unzipped packs, or both.",
                L"SkyPack Extractor",
                MB_OK | MB_ICONINFORMATION);
            return;
        }

        cancelToken_ = std::make_shared<sky::CancelToken>();
        scanning_ = true;
        closing_ = false;
        SetScanningControls(true);
        SetWindowTextW(status_, L"Starting scan...");

        const auto token = cancelToken_;
        worker_ = std::thread([this, request, token]() {
            try {
                auto result = sky::ScanAndExtract(
                    request,
                    *token,
                    [this](const sky::ProgressEvent& progress) {
                        UiEvent event;
                        event.type = UiEvent::Type::Progress;
                        event.progress = progress;
                        Enqueue(std::move(event));
                    },
                    [this](const sky::PackResult& pack) {
                        UiEvent event;
                        event.type = UiEvent::Type::Pack;
                        event.pack = std::make_shared<sky::PackResult>(pack);
                        Enqueue(std::move(event));
                    });
                UiEvent event;
                event.type = UiEvent::Type::Finished;
                event.result = std::make_shared<sky::ScanResult>(std::move(result));
                Enqueue(std::move(event));
            } catch (const std::exception& error) {
                UiEvent event;
                event.type = UiEvent::Type::Failed;
                event.error = sky::Utf8ToWide(error.what());
                Enqueue(std::move(event));
            }
        });
    }

    void CancelScan() {
        if (!scanning_ || !cancelToken_) return;
        cancelToken_->Cancel();
        EnableWindow(cancelButton_, FALSE);
        SetWindowTextW(status_, L"Cancelling after the current I/O chunk...");
        AppendLog(L"Cancellation requested.");
    }

    void SetScanningControls(bool scanning) {
        EnableWindow(inputEdit_, !scanning);
        EnableWindow(inputBrowse_, !scanning);
        EnableWindow(outputEdit_, !scanning);
        EnableWindow(outputBrowse_, !scanning);
        EnableWindow(includeZips_, !scanning);
        EnableWindow(includeFolders_, !scanning);
        EnableWindow(scanButton_, !scanning);
        EnableWindow(cancelButton_, scanning);
        EnableWindow(openOutputButton_, !scanning && finalResult_ != nullptr);
    }

    void Enqueue(UiEvent event) {
        if (!windowAlive_.load(std::memory_order_relaxed)) {
            return;
        }
        bool shouldPost = false;
        {
            std::lock_guard lock(eventMutex_);
            events_.push_back(std::move(event));
            if (!eventMessagePending_) {
                eventMessagePending_ = true;
                shouldPost = true;
            }
        }
        if (shouldPost) {
            PostMessageW(window_, kProcessEvents, 0, 0);
        }
    }

    void DrainEvents() {
        std::vector<UiEvent> batch;
        batch.reserve(kUiBatchSize);
        bool more = false;
        {
            std::lock_guard lock(eventMutex_);
            while (!events_.empty() && batch.size() < kUiBatchSize) {
                batch.push_back(std::move(events_.front()));
                events_.pop_front();
            }
            more = !events_.empty();
            if (!more) {
                eventMessagePending_ = false;
            }
        }
        for (auto& event : batch) {
            ProcessEvent(event);
        }
        if (more) {
            PostMessageW(window_, kProcessEvents, 0, 0);
        }
    }

    void ProcessEvent(UiEvent& event) {
        switch (event.type) {
            case UiEvent::Type::Progress:
                SetWindowTextW(status_, sky::Utf8ToWide(event.progress.message).c_str());
                AppendLog(sky::Utf8ToWide(event.progress.message));
                if (event.progress.total > 0) {
                    SendMessageW(
                        progress_,
                        PBM_SETRANGE32,
                        0,
                        static_cast<LPARAM>(event.progress.total));
                    SendMessageW(
                        progress_,
                        PBM_SETPOS,
                        static_cast<WPARAM>(event.progress.completed),
                        0);
                }
                break;
            case UiEvent::Type::Pack:
                if (event.pack) AddPack(*event.pack);
                break;
            case UiEvent::Type::Finished:
                FinishScan(event.result);
                break;
            case UiEvent::Type::Failed:
                FailScan(event.error);
                break;
        }
    }

    void AddPack(const sky::PackResult& pack) {
        const auto index = static_cast<int>(packs_.size());
        packs_.push_back(pack);

        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_PARAM;
        item.iItem = index;
        auto name = sky::Utf8ToWide(pack.name);
        item.pszText = name.data();
        item.lParam = index;
        ListView_InsertItem(results_, &item);

        SetListCell(index, 1, pack.kind == sky::PackKind::Zip ? L"ZIP" : L"Folder");
        SetListCell(index, 2, std::to_wstring(pack.layers.size()));
        const auto missing = std::count_if(
            pack.layers.begin(), pack.layers.end(),
            [](const auto& layer) { return layer.imageMissing; });
        SetListCell(index, 3, std::to_wstring(missing));
        SetListCell(index, 4, std::to_wstring(IssueCount(pack)));
        SetListCell(index, 5, sky::Utf8ToWide(pack.hash.substr(0, 12)));

        ++runningSummary_.packsScanned;
        runningSummary_.packsWithSky += pack.layers.empty() ? 0 : 1;
        runningSummary_.layers += pack.layers.size();
        runningSummary_.missingImages += static_cast<std::size_t>(missing);
        for (const auto& issue : pack.issues) {
            runningSummary_.warnings += issue.severity == sky::Severity::Warning ? 1 : 0;
            runningSummary_.errors += issue.severity == sky::Severity::Error ? 1 : 0;
        }
        UpdateMetrics(runningSummary_);

        if (selectedPack_ < 0) {
            ListView_SetItemState(results_, index, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(results_, index, FALSE);
        }
    }

    void SetListCell(int row, int column, const std::wstring& value) {
        ListView_SetItemText(
            results_, row, column, const_cast<wchar_t*>(value.c_str()));
    }

    void UpdateMetrics(const sky::ScanSummary& summary) {
        const std::array<std::wstring, 5> values = {
            L"Packs: " + std::to_wstring(summary.packsScanned),
            L"Layers: " + std::to_wstring(summary.layers),
            L"Missing: " + std::to_wstring(summary.missingImages),
            L"Warnings: " + std::to_wstring(summary.warnings + summary.errors),
            L"Duplicates: " + std::to_wstring(summary.duplicateImages),
        };
        for (std::size_t index = 0; index < metrics_.size(); ++index) {
            SetWindowTextW(metrics_[index], values[index].c_str());
        }
    }

    void FinishScan(const std::shared_ptr<sky::ScanResult>& result) {
        scanning_ = false;
        if (worker_.joinable()) worker_.join();
        finalResult_ = result;
        if (result) {
            packs_ = result->packs;
            UpdateMetrics(result->summary);
            SendMessageW(
                progress_,
                PBM_SETPOS,
                static_cast<WPARAM>(result->summary.packsScanned),
                0);
            SetWindowTextW(
                status_,
                result->cancelled ? L"Scan cancelled; partial catalog saved."
                                  : L"Scan complete.");
            if (selectedPack_ >= 0 && selectedPack_ < static_cast<int>(packs_.size())) {
                SelectPack(selectedPack_);
            }
        }
        SetScanningControls(false);
        if (closing_) {
            DestroyWindow(window_);
        }
    }

    void FailScan(const std::wstring& error) {
        scanning_ = false;
        if (worker_.joinable()) worker_.join();
        SetScanningControls(false);
        SetWindowTextW(status_, L"Scan failed.");
        AppendLog(L"ERROR: " + error);
        if (closing_) {
            DestroyWindow(window_);
            return;
        }
        MessageBoxW(window_, error.c_str(), L"Scan failed", MB_OK | MB_ICONERROR);
    }

    void AppendLog(const std::wstring& message) {
        const auto line = TimePrefix() + message;
        logLines_.push_back(line);
        bool rebuild = false;
        if (logLines_.size() > 2200) {
            while (logLines_.size() > 1800) {
                logLines_.pop_front();
            }
            rebuild = true;
        }

        if (rebuild) {
            std::wostringstream all;
            for (const auto& existing : logLines_) {
                all << existing << L"\r\n";
            }
            SetWindowTextW(log_, all.str().c_str());
        } else {
            const auto appended = line + L"\r\n";
            SendMessageW(log_, EM_SETSEL, static_cast<WPARAM>(-1), static_cast<LPARAM>(-1));
            SendMessageW(
                log_,
                EM_REPLACESEL,
                FALSE,
                reinterpret_cast<LPARAM>(appended.c_str()));
        }
    }

    void SelectPack(int row) {
        if (row < 0 || row >= static_cast<int>(packs_.size())) return;
        selectedPack_ = row;
        SendMessageW(layers_, CB_RESETCONTENT, 0, 0);
        const auto& pack = packs_[static_cast<std::size_t>(row)];
        for (const auto& layer : pack.layers) {
            const auto label = sky::Utf8ToWide(layer.worldId + " / " + layer.layerId);
            SendMessageW(
                layers_,
                CB_ADDSTRING,
                0,
                reinterpret_cast<LPARAM>(label.c_str()));
        }
        if (!pack.layers.empty()) {
            SendMessageW(layers_, CB_SETCURSEL, 0, 0);
            ShowSelectedLayer();
        } else {
            SetPreview({}, L"No custom sky layers found");
            std::wostringstream details;
            details << L"Pack\r\n" << sky::Utf8ToWide(pack.name) << L"\r\n\r\n";
            for (const auto& issue : pack.issues) {
                details << L"[" << sky::Utf8ToWide(issue.code) << L"] "
                        << sky::Utf8ToWide(issue.message) << L"\r\n";
            }
            SetWindowTextW(settings_, details.str().c_str());
        }
    }

    void ShowSelectedLayer() {
        if (selectedPack_ < 0 || selectedPack_ >= static_cast<int>(packs_.size())) return;
        const int layerIndex = static_cast<int>(SendMessageW(layers_, CB_GETCURSEL, 0, 0));
        const auto& pack = packs_[static_cast<std::size_t>(selectedPack_)];
        if (layerIndex < 0 || layerIndex >= static_cast<int>(pack.layers.size())) return;
        const auto& layer = pack.layers[static_cast<std::size_t>(layerIndex)];

        if (!layer.outputPaths.image.empty() && std::filesystem::exists(layer.outputPaths.image)) {
            SetPreview(layer.outputPaths.image, L"Loading preview...");
        } else {
            SetPreview({}, L"Sky image is missing");
        }

        std::wostringstream details;
        details << L"Pack\r\n" << sky::Utf8ToWide(pack.name) << L"\r\n\r\n";
        details << L"Layer\r\n" << sky::Utf8ToWide(layer.id) << L"\r\n";
        details << L"Layout: " << sky::Utf8ToWide(layer.layout) << L"\r\n";
        details << L"Properties: " << sky::Utf8ToWide(layer.propertiesPath) << L"\r\n";
        details << L"Image: "
                << (layer.resolvedImagePath.empty()
                        ? L"(missing)"
                        : sky::Utf8ToWide(layer.resolvedImagePath))
                << L"\r\n";
        if (!layer.imageHash.empty()) {
            details << L"SHA-256: " << sky::Utf8ToWide(layer.imageHash) << L"\r\n";
            details << L"Bytes: " << layer.imageSizeBytes << L"\r\n";
        }
        if (layer.duplicateImageOf) {
            details << L"Duplicate of: "
                    << sky::Utf8ToWide(
                           layer.duplicateImageOf->packName + " / " +
                           layer.duplicateImageOf->layerId)
                    << L"\r\n";
        }

        details << L"\r\nNormalized settings\r\n";
        if (layer.settings.normalized.empty()) {
            details << L"(none)\r\n";
        } else {
            for (const auto& [key, value] : layer.settings.normalized) {
                details << sky::Utf8ToWide(key) << L" = " << sky::Utf8ToWide(value)
                        << L"\r\n";
            }
        }
        if (!layer.settings.unknown.empty()) {
            details << L"\r\nCustom settings\r\n";
            for (const auto& [key, values] : layer.settings.unknown) {
                for (const auto& value : values) {
                    details << sky::Utf8ToWide(key) << L" = "
                            << sky::Utf8ToWide(value) << L"\r\n";
                }
            }
        }
        details << L"\r\nRaw properties\r\n"
                << sky::Utf8ToWide(layer.settings.rawText);
        SetWindowTextW(settings_, details.str().c_str());
    }

    void SetPreview(const std::filesystem::path& path, const std::wstring& message) {
        previewImage_.reset();
        previewMessage_ = message;
        if (!path.empty()) {
            auto image = std::make_unique<Gdiplus::Image>(path.c_str(), FALSE);
            if (image->GetLastStatus() == Gdiplus::Ok) {
                previewImage_ = std::move(image);
                previewMessage_.clear();
            } else {
                previewMessage_ = L"Preview could not decode this image";
            }
        }
        InvalidateRect(preview_, nullptr, TRUE);
    }

    void OpenOutput() {
        std::filesystem::path output;
        if (finalResult_) {
            output = finalResult_->outputPath;
        } else {
            const auto selected = ControlText(outputEdit_);
            if (!selected.empty()) output = std::filesystem::path(selected) / L"sky-library";
        }
        if (output.empty() || !std::filesystem::exists(output)) return;
        ShellExecuteW(window_, L"open", output.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void OnClose() {
        if (!scanning_) {
            DestroyWindow(window_);
            return;
        }
        const auto answer = MessageBoxW(
            window_,
            L"A scan is still running. Cancel it and close the app?",
            L"SkyPack Extractor",
            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        if (answer == IDYES) {
            closing_ = true;
            CancelScan();
        }
    }

    HINSTANCE instance_ = nullptr;
    HWND window_ = nullptr;
    UINT dpi_ = 96;
    bool smokeTest_ = false;
    bool scanning_ = false;
    bool closing_ = false;
    std::atomic_bool windowAlive_{true};

    HFONT fontNormal_ = nullptr;
    HFONT fontBold_ = nullptr;
    HFONT fontTitle_ = nullptr;
    HBRUSH backgroundBrush_ = nullptr;

    HWND title_ = nullptr;
    HWND subtitle_ = nullptr;
    HWND inputLabel_ = nullptr;
    HWND inputEdit_ = nullptr;
    HWND inputBrowse_ = nullptr;
    HWND outputLabel_ = nullptr;
    HWND outputEdit_ = nullptr;
    HWND outputBrowse_ = nullptr;
    HWND includeZips_ = nullptr;
    HWND includeFolders_ = nullptr;
    HWND scanButton_ = nullptr;
    HWND cancelButton_ = nullptr;
    HWND openOutputButton_ = nullptr;
    HWND progress_ = nullptr;
    HWND status_ = nullptr;
    std::array<HWND, 5> metrics_{};
    HWND resultsLabel_ = nullptr;
    HWND results_ = nullptr;
    HWND logLabel_ = nullptr;
    HWND log_ = nullptr;
    HWND layerLabel_ = nullptr;
    HWND layers_ = nullptr;
    HWND previewLabel_ = nullptr;
    HWND preview_ = nullptr;
    HWND settingsLabel_ = nullptr;
    HWND settings_ = nullptr;

    std::thread worker_;
    std::shared_ptr<sky::CancelToken> cancelToken_;
    std::mutex eventMutex_;
    std::deque<UiEvent> events_;
    bool eventMessagePending_ = false;

    std::vector<sky::PackResult> packs_;
    std::shared_ptr<sky::ScanResult> finalResult_;
    sky::ScanSummary runningSummary_;
    int selectedPack_ = -1;
    std::deque<std::wstring> logLines_;
    std::unique_ptr<Gdiplus::Image> previewImage_;
    std::wstring previewMessage_;
};

LRESULT CALLBACK PreviewWindowProc(
    HWND window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (message == WM_PAINT && app) {
        PAINTSTRUCT paint{};
        const auto device = BeginPaint(window, &paint);
        app->PaintPreview(window, device);
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool HasArgument(const wchar_t* expected) {
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments) return false;
    bool found = false;
    for (int index = 1; index < count; ++index) {
        if (_wcsicmp(arguments[index], expected) == 0) {
            found = true;
            break;
        }
    }
    LocalFree(arguments);
    return found;
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES |
                                                   ICC_LISTVIEW_CLASSES |
                                                   ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&controls);

    const auto comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;
    if (Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr) != Gdiplus::Ok) {
        if (SUCCEEDED(comResult)) CoUninitialize();
        return 1;
    }

    int exitCode = 1;
    {
        App app(instance, HasArgument(L"--smoke-test"));
        if (app.Create()) {
            exitCode = app.Run();
        } else {
            MessageBoxW(
                nullptr,
                L"SkyPack Extractor could not create its main window.",
                L"Startup failed",
                MB_OK | MB_ICONERROR);
        }
    }

    Gdiplus::GdiplusShutdown(gdiplusToken);
    if (SUCCEEDED(comResult)) CoUninitialize();
    return exitCode;
}
