#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
// QuickClip v5: automatic text-context visibility with manual hotkey pinning.
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <UIAutomation.h>
#include <oleauto.h>
#include <string>
#include <vector>
#include <fstream>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "resource.h"

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "UIAutomationCore.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "ole32.lib")

namespace {
    constexpr wchar_t kClassName[] = L"QuickClipWindow";
    constexpr UINT kHotkeyId = 1;
    constexpr UINT kTrayId = 100;
    constexpr int kWindowWidth = 190;
    constexpr int kWindowHeight = 46;
    constexpr int kHistoryPanelHeight = 188;
    constexpr int kExpandedHeight = kWindowHeight + kHistoryPanelHeight;
    constexpr int kHistoryRowHeight = 23;
    constexpr int kButtonCount = 5;
    constexpr int kButtonWidth = 32;
    constexpr int kButtonLeft = 7;
    constexpr int kButtonTop = 7;
    constexpr int kButtonHeight = 32;
    constexpr int kButtonGap = 5;
    constexpr UINT WM_TRAY = WM_APP + 1;
    constexpr UINT WM_APP_CHECK_TEXT_CONTEXT = WM_APP + 10;
    constexpr UINT WM_APP_HIDE_FOR_TYPING = WM_APP + 11;
    constexpr UINT_PTR kContextTimerId = 10;

    enum ButtonId { Cut = 101, Copy, Paste, History, Close };

    HWND g_main = nullptr;
    HWND g_lastTarget = nullptr;
    NOTIFYICONDATAW g_tray{};
    std::vector<std::wstring> g_items;
    std::wstring g_historyPath;
    std::wstring g_positionPath;
    bool g_dark = false;
    bool g_historyOpen = false;
    // Automatic mode shows the toolbar only during text interactions. Manual mode pins it.
    bool g_manualMode = false;
    int g_historyScroll = 0;
    int g_historySelected = -1;
    int g_historyHovered = -1;
    HWINEVENTHOOK g_foregroundHook = nullptr;
    int g_hoveredButton = -1;
    bool g_mouseDown = false;
    bool g_dragging = false;
    HHOOK g_mouseHook = nullptr;
    HHOOK g_keyboardHook = nullptr;
    IUIAutomation* g_automation = nullptr;
    bool g_comInitialized = false;
    bool g_hookMouseDown = false;
    bool g_pendingWasDrag = false;
    POINT g_hookMouseStart{};
    POINT g_pendingCursor{};
    POINT g_dragStartScreen{};
    POINT g_windowStart{};

    bool IsDarkMode() {
        DWORD value = 1, bytes = sizeof(value);
        HKEY key{};
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, KEY_READ, &key) == ERROR_SUCCESS) {
            RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr,
                reinterpret_cast<BYTE*>(&value), &bytes);
            RegCloseKey(key);
        }
        return value == 0;
    }

    std::wstring GetDataDirectory() {
        PWSTR path = nullptr;
        std::wstring result;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path))) {
            result = path;
            CoTaskMemFree(path);
            result += L"\\QuickClip";
            CreateDirectoryW(result.c_str(), nullptr);
        }
        return result;
    }

    void LoadHistory() {
        g_items.clear();
        std::ifstream file(g_historyPath, std::ios::binary);
        if (!file) return;
        uint32_t count = 0;
        file.read(reinterpret_cast<char*>(&count), sizeof(count));
        if (!file || count > 20) return;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t chars = 0;
            file.read(reinterpret_cast<char*>(&chars), sizeof(chars));
            if (!file || chars > 1000000) break;
            std::wstring item(chars, L'\0');
            file.read(reinterpret_cast<char*>(item.data()), chars * sizeof(wchar_t));
            if (!file) break;
            g_items.push_back(std::move(item));
        }
    }

    void SaveHistory() {
        // Write to a temporary file first so an interrupted write cannot destroy
        // the last valid history file.
        const std::wstring tempPath = g_historyPath + L".tmp";
        {
            std::ofstream file(tempPath, std::ios::binary | std::ios::trunc);
            if (!file) return;
            const uint32_t count = static_cast<uint32_t>((std::min)(g_items.size(), size_t{ 20 }));
            file.write(reinterpret_cast<const char*>(&count), sizeof(count));
            for (uint32_t i = 0; i < count && file; ++i) {
                const uint32_t chars = static_cast<uint32_t>(g_items[i].size());
                file.write(reinterpret_cast<const char*>(&chars), sizeof(chars));
                file.write(reinterpret_cast<const char*>(g_items[i].data()), chars * sizeof(wchar_t));
            }
            file.flush();
            if (!file) { file.close(); DeleteFileW(tempPath.c_str()); return; }
        }
        if (!MoveFileExW(tempPath.c_str(), g_historyPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tempPath.c_str());
        }
    }

    bool ClipboardContainsNonTextPayload() {
        return IsClipboardFormatAvailable(CF_HDROP) ||
            IsClipboardFormatAvailable(CF_BITMAP) ||
            IsClipboardFormatAvailable(CF_DIB) ||
            IsClipboardFormatAvailable(CF_DIBV5) ||
            IsClipboardFormatAvailable(CF_TIFF) ||
            IsClipboardFormatAvailable(CF_METAFILEPICT) ||
            IsClipboardFormatAvailable(CF_ENHMETAFILE);
    }

    void CaptureTextClipboard() {
        if (!OpenClipboard(g_main)) return;
        if (ClipboardContainsNonTextPayload() || !IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            CloseClipboard();
            return;
        }
        HANDLE handle = GetClipboardData(CF_UNICODETEXT);
        if (!handle) { CloseClipboard(); return; }
        const wchar_t* data = static_cast<const wchar_t*>(GlobalLock(handle));
        if (!data) { CloseClipboard(); return; }
        std::wstring text(data);
        GlobalUnlock(handle);
        CloseClipboard();
        if (text.empty()) return;
        // Avoid persisting unusually large clipboard payloads as history entries.
        if (text.size() > 1000000) return;
        if (!g_items.empty() && g_items.front() == text) return;
        g_items.insert(g_items.begin(), std::move(text));
        if (g_items.size() > 20) g_items.resize(20);
        SaveHistory();
        if (g_historyOpen && g_main) InvalidateRect(g_main, nullptr, FALSE);
    }

    void SetClipboardText(const std::wstring& text) {
        if (!OpenClipboard(g_main)) return;
        EmptyClipboard();
        const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (memory) {
            void* destination = GlobalLock(memory);
            if (destination) {
                memcpy(destination, text.c_str(), bytes);
                GlobalUnlock(memory);
                if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
            }
            else GlobalFree(memory);
        }
        CloseClipboard();
    }

    void SendShortcut(WORD key) {
        HWND target = g_lastTarget;
        if (!target || !IsWindow(target)) return;

        target = GetAncestor(target, GA_ROOT);
        if (!target || !IsWindow(target)) return;

        // Restore the application that was active before QuickClip was used.
        // Attach input queues while changing foreground focus so the target
        // application can receive the shortcut rather than the toolbar.
        const DWORD currentThread = GetCurrentThreadId();
        const DWORD targetThread = GetWindowThreadProcessId(target, nullptr);
        const bool attached = targetThread && targetThread != currentThread &&
            AttachThreadInput(currentThread, targetThread, TRUE) != FALSE;

        if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
        SetForegroundWindow(target);

        // Give Windows a moment to complete the foreground/focus transition.
        // Without this, the letter key can occasionally arrive before Ctrl is
        // interpreted in the restored application (for example, Notepad).
        Sleep(40);

        INPUT input[4]{};
        for (auto& event : input) event.type = INPUT_KEYBOARD;

        input[0].ki.wVk = VK_LCONTROL;
        input[1].ki.wVk = key;
        input[2].ki.wVk = key;
        input[2].ki.dwFlags = KEYEVENTF_KEYUP;
        input[3].ki.wVk = VK_LCONTROL;
        input[3].ki.dwFlags = KEYEVENTF_KEYUP;

        // Send the modifier and key as one ordered input batch.
        const UINT sent = SendInput(4, input, sizeof(INPUT));

        if (attached) AttachThreadInput(currentThread, targetThread, FALSE);

        // If Windows rejected the input batch, do not leave Ctrl logically held.
        if (sent != 4) {
            keybd_event(key, 0, KEYEVENTF_KEYUP, 0);
            keybd_event(VK_LCONTROL, 0, KEYEVENTF_KEYUP, 0);
        }
    }

    void SaveWindowPosition() {
        if (!g_main || !g_positionPath.size()) return;
        RECT r{};
        if (!GetWindowRect(g_main, &r)) return;
        wchar_t x[32]{}, y[32]{};
        _itow_s(r.left, x, 10);
        _itow_s(r.top, y, 10);
        WritePrivateProfileStringW(L"Window", L"X", x, g_positionPath.c_str());
        WritePrivateProfileStringW(L"Window", L"Y", y, g_positionPath.c_str());
    }

    POINT LoadWindowPosition() {
        POINT p{ 120, 120 };
        if (g_positionPath.empty()) return p;
        p.x = GetPrivateProfileIntW(L"Window", L"X", p.x, g_positionPath.c_str());
        p.y = GetPrivateProfileIntW(L"Window", L"Y", p.y, g_positionPath.c_str());
        RECT r{ p.x, p.y, p.x + kWindowWidth, p.y + kWindowHeight };
        HMONITOR monitor = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (monitor && GetMonitorInfoW(monitor, &mi)) {
            const RECT& work = mi.rcWork;
            p.x = (std::max)(work.left, (std::min)(p.x, work.right - kWindowWidth));
            p.y = (std::max)(work.top, (std::min)(p.y, work.bottom - kWindowHeight));
        }
        return p;
    }

    void RepaintTheme() {
        g_dark = IsDarkMode();
        BOOL dark = g_dark ? TRUE : FALSE;
        if (g_main) DwmSetWindowAttribute(g_main, 20, &dark, sizeof(dark));
        if (g_main) InvalidateRect(g_main, nullptr, TRUE);
    }

    int ButtonAtPoint(POINT point) {
        for (int i = 0; i < kButtonCount; ++i) {
            const int left = kButtonLeft + i * (kButtonWidth + kButtonGap);
            RECT r{ left, kButtonTop, left + kButtonWidth, kButtonTop + kButtonHeight };
            if (PtInRect(&r, point)) return i;
        }
        return -1;
    }

    int HistoryItemAtPoint(POINT point) {
        const int listTop = kWindowHeight + 27;
        const int listBottom = kWindowHeight + 147;
        if (!g_historyOpen || point.x < 8 || point.x >= kWindowWidth - 8 ||
            point.y < listTop + 1 || point.y >= listBottom - 1) return -1;
        const int row = (point.y - (listTop + 1)) / kHistoryRowHeight;
        const int index = g_historyScroll + row;
        return index >= 0 && index < static_cast<int>(g_items.size()) ? index : -1;
    }

    void DrawMain(HWND hwnd) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{}; GetClientRect(hwnd, &client);
        const COLORREF background = g_dark ? RGB(30, 30, 30) : RGB(248, 248, 248);
        const COLORREF panel = g_dark ? RGB(36, 36, 36) : RGB(250, 250, 250);
        const COLORREF text = g_dark ? RGB(238, 238, 238) : RGB(35, 35, 35);
        const COLORREF muted = g_dark ? RGB(160, 160, 160) : RGB(105, 105, 105);
        const COLORREF border = g_dark ? RGB(65, 65, 65) : RGB(218, 218, 218);
        HBRUSH bg = CreateSolidBrush(background);
        FillRect(dc, &client, bg); DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);

        const wchar_t* glyphs[] = { L"\xE8C6", L"\xE8C8", L"\xE77F", L"\xE81C", L"\xE8BB" };
        HFONT iconFont = CreateFontW(-18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
        HFONT oldFont = static_cast<HFONT>(SelectObject(dc, iconFont));
        for (int i = 0; i < kButtonCount; ++i) {
            const int left = kButtonLeft + i * (kButtonWidth + kButtonGap);
            RECT r{ left, kButtonTop, left + kButtonWidth, kButtonTop + kButtonHeight };
            COLORREF fillColor = (i == g_hoveredButton)
                ? (g_dark ? RGB(75, 75, 75) : RGB(218, 228, 240))
                : (g_dark ? RGB(43, 43, 43) : RGB(239, 239, 239));
            COLORREF borderColor = (i == g_hoveredButton)
                ? (g_dark ? RGB(105, 105, 105) : RGB(160, 180, 205)) : border;
            HBRUSH button = CreateSolidBrush(fillColor);
            HPEN pen = CreatePen(PS_SOLID, 1, borderColor);
            HGDIOBJ oldPen = SelectObject(dc, pen), oldBrush = SelectObject(dc, button);
            RoundRect(dc, r.left, r.top, r.right, r.bottom, 7, 7);
            SelectObject(dc, oldPen); SelectObject(dc, oldBrush);
            DeleteObject(pen); DeleteObject(button);
            SetTextColor(dc, text);
            DrawTextW(dc, glyphs[i], -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        SelectObject(dc, oldFont); DeleteObject(iconFont);

        if (g_historyOpen) {
            RECT panelRect{ 0, kWindowHeight, kWindowWidth, kExpandedHeight };
            HBRUSH panelBrush = CreateSolidBrush(panel);
            FillRect(dc, &panelRect, panelBrush); DeleteObject(panelBrush);
            HPEN linePen = CreatePen(PS_SOLID, 1, border);
            HGDIOBJ oldPen = SelectObject(dc, linePen);
            MoveToEx(dc, 0, kWindowHeight, nullptr); LineTo(dc, kWindowWidth, kWindowHeight);
            SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, 1, kWindowHeight + 1, kWindowWidth - 1, kExpandedHeight - 1);
            SelectObject(dc, oldPen); DeleteObject(linePen);

            HFONT normalFont = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            oldFont = static_cast<HFONT>(SelectObject(dc, normalFont));
            SetTextColor(dc, text);
            RECT heading{ 10, kWindowHeight + 5, 112, kWindowHeight + 23 };
            DrawTextW(dc, L"History", -1, &heading, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            // Compact item-count indicator in the panel header.
            wchar_t countText[24]{};
            swprintf_s(countText, L"%zu / 20", g_items.size());
            SetTextColor(dc, muted);
            RECT countRect{ kWindowWidth - 58, kWindowHeight + 5, kWindowWidth - 10, kWindowHeight + 23 };
            DrawTextW(dc, countText, -1, &countRect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

            const int listTop = kWindowHeight + 27;
            const int listBottom = kWindowHeight + 147;
            RECT listRect{ 7, listTop, kWindowWidth - 7, listBottom };
            HBRUSH listBrush = CreateSolidBrush(g_dark ? RGB(25, 25, 25) : RGB(255, 255, 255));
            FillRect(dc, &listRect, listBrush); DeleteObject(listBrush);
            HPEN listPen = CreatePen(PS_SOLID, 1, border);
            HGDIOBJ oldListPen = SelectObject(dc, listPen);
            SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, listRect.left, listRect.top, listRect.right, listRect.bottom);
            SelectObject(dc, oldListPen); DeleteObject(listPen);

            const int visibleRows = (listBottom - listTop - 2) / kHistoryRowHeight;
            if (g_items.empty()) {
                RECT emptyRect = listRect;
                InflateRect(&emptyRect, -6, -4);
                SetTextColor(dc, muted);
                DrawTextW(dc, L"Your copied text will appear here", -1, &emptyRect,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
            for (int row = 0; row < visibleRows; ++row) {
                const int index = g_historyScroll + row;
                if (index >= static_cast<int>(g_items.size())) break;
                RECT itemRect{ listRect.left + 1, listTop + 1 + row * kHistoryRowHeight,
                               listRect.right - 1, listTop + 1 + (row + 1) * kHistoryRowHeight };
                if (index == g_historySelected || index == g_historyHovered) {
                    const bool selected = index == g_historySelected;
                    COLORREF highlight = selected
                        ? (g_dark ? RGB(58, 76, 96) : RGB(215, 231, 249))
                        : (g_dark ? RGB(48, 48, 48) : RGB(240, 244, 249));
                    HBRUSH itemBrush = CreateSolidBrush(highlight);
                    FillRect(dc, &itemRect, itemBrush); DeleteObject(itemBrush);
                }
                std::wstring preview = g_items[static_cast<size_t>(index)];
                std::replace(preview.begin(), preview.end(), L'\n', L' ');
                std::replace(preview.begin(), preview.end(), L'\r', L' ');
                if (preview.empty()) preview = L"(empty text)";
                itemRect.left += 7; itemRect.right -= 7;
                SetTextColor(dc, text);
                DrawTextW(dc, preview.c_str(), -1, &itemRect,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                if (row < visibleRows - 1 && index + 1 < static_cast<int>(g_items.size())) {
                    HPEN separator = CreatePen(PS_SOLID, 1, g_dark ? RGB(43, 43, 43) : RGB(244, 244, 244));
                    HGDIOBJ previousPen = SelectObject(dc, separator);
                    MoveToEx(dc, listRect.left + 5, itemRect.bottom, nullptr);
                    LineTo(dc, listRect.right - 5, itemRect.bottom);
                    SelectObject(dc, previousPen); DeleteObject(separator);
                }
            }

            // A slim scrollbar communicates that older entries are available.
            if (g_items.size() > static_cast<size_t>(visibleRows)) {
                const int trackTop = listTop + 4;
                const int trackBottom = listBottom - 4;
                const int trackHeight = trackBottom - trackTop;
                const int thumbHeight = (std::max)(18, trackHeight * visibleRows / static_cast<int>(g_items.size()));
                const int maxScroll = static_cast<int>(g_items.size()) - visibleRows;
                const int thumbTravel = trackHeight - thumbHeight;
                const int thumbTop = trackTop + (maxScroll > 0 ? thumbTravel * g_historyScroll / maxScroll : 0);
                RECT thumbRect{ listRect.right - 4, thumbTop, listRect.right - 2, thumbTop + thumbHeight };
                HBRUSH thumbBrush = CreateSolidBrush(g_dark ? RGB(105, 105, 105) : RGB(190, 190, 190));
                FillRect(dc, &thumbRect, thumbBrush); DeleteObject(thumbBrush);
            }

            auto drawSmallButton = [&](RECT r, const wchar_t* caption, bool hovered) {
                HBRUSH b = CreateSolidBrush(hovered ? (g_dark ? RGB(75, 75, 75) : RGB(218, 228, 240))
                    : (g_dark ? RGB(48, 48, 48) : RGB(240, 240, 240)));
                HPEN p = CreatePen(PS_SOLID, 1, border);
                HGDIOBJ op = SelectObject(dc, p), ob = SelectObject(dc, b);
                RoundRect(dc, r.left, r.top, r.right, r.bottom, 5, 5);
                SelectObject(dc, op); SelectObject(dc, ob); DeleteObject(p); DeleteObject(b);
                SetTextColor(dc, text);
                DrawTextW(dc, caption, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                };
            RECT clearRect{ 8, kWindowHeight + 155, 88, kWindowHeight + 180 };
            RECT doneRect{ 111, kWindowHeight + 155, 182, kWindowHeight + 180 };
            drawSmallButton(clearRect, L"Clear", g_hoveredButton == 5);
            drawSmallButton(doneRect, L"Done", g_hoveredButton == 6);
            SelectObject(dc, oldFont); DeleteObject(normalFont);
        }
        EndPaint(hwnd, &ps);
    }

    void HideToolbarAndHistory() {
        if (g_main && IsWindow(g_main)) {
            g_historyOpen = false;
            SetWindowPos(g_main, nullptr, 0, 0, kWindowWidth, kWindowHeight,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            ShowWindow(g_main, SW_HIDE);
        }
    }

    void ToggleToolbar() {
        if (!g_main) return;

        // Ctrl+Alt+V toggles manual/pinned mode. If the toolbar was appearing
        // automatically, the first shortcut pins it; the next shortcut hides it.
        if (g_manualMode) {
            g_manualMode = false;
            HideToolbarAndHistory();
            return;
        }

        g_manualMode = true;
        ShowWindow(g_main, SW_SHOW);
        SetWindowPos(g_main, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    void ToggleHistory() {
        if (!g_main) return;
        g_historyOpen = !g_historyOpen;
        g_historyHovered = -1;
        if (g_historyOpen) {
            const int maxScroll = (std::max)(0, static_cast<int>(g_items.size()) - 5);
            g_historyScroll = (std::min)(g_historyScroll, maxScroll);
        }
        SetWindowPos(g_main, HWND_TOPMOST, 0, 0, kWindowWidth,
            g_historyOpen ? kExpandedHeight : kWindowHeight,
            SWP_NOMOVE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(g_main, nullptr, TRUE);
    }


    void PasteHistoryItem(int index) {
        if (index < 0 || index >= static_cast<int>(g_items.size())) return;
        const std::wstring text = g_items[static_cast<size_t>(index)];
        SetClipboardText(text);
        g_historyOpen = false;
        g_historyHovered = -1;
        SetWindowPos(g_main, nullptr, 0, 0, kWindowWidth, kWindowHeight,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(g_main, nullptr, TRUE);
        SendShortcut('V');
    }

    void CALLBACK ForegroundChanged(HWINEVENTHOOK, DWORD, HWND window, LONG, LONG, DWORD, DWORD) {
        if (!window || window == g_main) return;
        if (IsChild(g_main, window)) return;
        g_lastTarget = window;
    }

    bool IsPointInsideQuickClip(POINT point) {
        if (!g_main || !IsWindow(g_main)) return false;
        RECT r{};
        if (!GetWindowRect(g_main, &r)) return false;
        return PtInRect(&r, point) != FALSE;
    }

    bool ElementHasSelectedText(IUIAutomationElement* element) {
        if (!element) return false;

        IUnknown* unknownPattern = nullptr;
        IUIAutomationTextPattern* textPattern = nullptr;
        bool hasSelectedText = false;
        if (SUCCEEDED(element->GetCurrentPattern(UIA_TextPatternId, &unknownPattern)) &&
            unknownPattern) {
            if (SUCCEEDED(unknownPattern->QueryInterface(
                IID_PPV_ARGS(&textPattern))) && textPattern) {
                IUIAutomationTextRangeArray* ranges = nullptr;
                if (SUCCEEDED(textPattern->GetSelection(&ranges)) && ranges) {
                    int length = 0;
                    if (SUCCEEDED(ranges->get_Length(&length))) {
                        for (int i = 0; i < length && !hasSelectedText; ++i) {
                            IUIAutomationTextRange* range = nullptr;
                            if (SUCCEEDED(ranges->GetElement(i, &range)) && range) {
                                BSTR selectedText = nullptr;
                                if (SUCCEEDED(range->GetText(-1, &selectedText)) &&
                                    selectedText && SysStringLen(selectedText) > 0) {
                                    hasSelectedText = true;
                                }
                                if (selectedText) SysFreeString(selectedText);
                                range->Release();
                            }
                        }
                    }
                    ranges->Release();
                }
                textPattern->Release();
            }
            unknownPattern->Release();
        }
        return hasSelectedText;
    }

    bool HasSelectedTextAtElementOrParent(IUIAutomationElement* start) {
        if (!start || !g_automation) return false;

        IUIAutomationTreeWalker* walker = nullptr;
        if (FAILED(g_automation->get_ControlViewWalker(&walker)) || !walker) {
            return ElementHasSelectedText(start);
        }

        IUIAutomationElement* current = start;
        current->AddRef();
        bool found = false;
        // Browser text is often exposed on a parent Document element rather than
        // on the leaf Text element directly under the pointer.
        for (int depth = 0; current && depth < 10 && !found; ++depth) {
            found = ElementHasSelectedText(current);
            if (found) break;
            IUIAutomationElement* parent = nullptr;
            if (FAILED(walker->GetParentElement(current, &parent)) || !parent) break;
            current->Release();
            current = parent;
        }
        if (current) current->Release();
        walker->Release();
        return found;
    }

    bool IsEditableTextElementAtPoint(POINT point) {
        if (!g_automation) return false;

        IUIAutomationElement* element = nullptr;
        if (FAILED(g_automation->ElementFromPoint(point, &element)) || !element) return false;

        IUIAutomationTreeWalker* walker = nullptr;
        if (FAILED(g_automation->get_ControlViewWalker(&walker)) || !walker) {
            CONTROLTYPEID type = 0;
            const bool editable = SUCCEEDED(element->get_CurrentControlType(&type)) &&
                type == UIA_EditControlTypeId;
            element->Release();
            return editable;
        }

        bool editable = false;
        IUIAutomationElement* current = element;
        current->AddRef();
        // Only accept actual Edit controls for a plain click. A browser's whole
        // Document is not an editable field; accepting it caused popups on links,
        // buttons and ordinary page clicks.
        for (int depth = 0; current && depth < 6 && !editable; ++depth) {
            CONTROLTYPEID type = 0;
            if (SUCCEEDED(current->get_CurrentControlType(&type)) &&
                type == UIA_EditControlTypeId) {
                editable = true;
                break;
            }
            IUIAutomationElement* parent = nullptr;
            if (FAILED(walker->GetParentElement(current, &parent)) || !parent) break;
            current->Release();
            current = parent;
        }
        if (current) current->Release();
        walker->Release();
        element->Release();
        return editable;
    }

    bool FocusIsTextContext(bool requireSelection, POINT point) {
        if (!g_automation) return false;

        // Only show the toolbar when actual text is selected.
        // Ordinary clicks inside editable fields must not trigger it.
        if (!requireSelection) return false;

        // Check both the element under the mouse and the focused element.
        IUIAutomationElement* underPointer = nullptr;
        if (SUCCEEDED(g_automation->ElementFromPoint(point, &underPointer)) && underPointer) {
            const bool selected = HasSelectedTextAtElementOrParent(underPointer);
            underPointer->Release();
            if (selected) return true;
        }

        IUIAutomationElement* focused = nullptr;
        if (SUCCEEDED(g_automation->GetFocusedElement(&focused)) && focused) {
            const bool selected = HasSelectedTextAtElementOrParent(focused);
            focused->Release();
            if (selected) return true;
        }

        return false;
    }

    void ShowToolbarNearCursor(POINT cursor) {
        if (!g_main || !IsWindow(g_main)) return;

        g_historyOpen = false;
        g_historyHovered = -1;
        SetWindowPos(g_main, nullptr, 0, 0, kWindowWidth, kWindowHeight,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

        HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        if (monitor && GetMonitorInfoW(monitor, &mi)) work = mi.rcWork;

        constexpr int offset = 14;
        int x = cursor.x + offset;
        int y = cursor.y + offset;
        if (x + kWindowWidth > work.right) x = cursor.x - kWindowWidth - offset;
        if (y + kWindowHeight > work.bottom) y = cursor.y - kWindowHeight - offset;

        // RECT coordinates are LONG while the calculated window coordinates are int.
        // Convert explicitly so std::min/std::max receive matching types.
        const int workLeft = static_cast<int>(work.left);
        const int workTop = static_cast<int>(work.top);
        const int workRight = static_cast<int>(work.right);
        const int workBottom = static_cast<int>(work.bottom);
        x = (std::max)(workLeft, (std::min)(x, workRight - kWindowWidth));
        y = (std::max)(workTop, (std::min)(y, workBottom - kWindowHeight));

        SetWindowPos(g_main, HWND_TOPMOST, x, y, kWindowWidth, kWindowHeight,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(g_main, nullptr, TRUE);
    }

    LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wp, LPARAM lp) {
        if (code == HC_ACTION && g_main) {
            const auto* data = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            if (wp == WM_LBUTTONDOWN) {
                g_hookMouseDown = true;
                g_hookMouseStart = data->pt;
            }
            else if (wp == WM_LBUTTONUP && g_hookMouseDown) {
                g_hookMouseDown = false;
                const int dx = data->pt.x - g_hookMouseStart.x;
                const int dy = data->pt.y - g_hookMouseStart.y;
                const bool dragged = (abs(dx) >= 4 || abs(dy) >= 4);
                if (!g_manualMode && !IsPointInsideQuickClip(data->pt)) {
                    g_pendingCursor = data->pt;
                    g_pendingWasDrag = dragged;
                    PostMessageW(g_main, WM_APP_CHECK_TEXT_CONTEXT, 0, 0);
                }
            }
        }
        return CallNextHookEx(g_mouseHook, code, wp, lp);
    }

    bool IsTypingKey(WPARAM key) {
        if (key == VK_BACK || key == VK_DELETE || key == VK_RETURN ||
            key == VK_SPACE || key == VK_TAB) return true;
        if ((key >= '0' && key <= '9') || (key >= 'A' && key <= 'Z')) return true;
        if (key >= VK_NUMPAD0 && key <= VK_DIVIDE) return true;
        if (key >= VK_OEM_1 && key <= VK_OEM_3) return true;
        if (key >= VK_OEM_4 && key <= VK_OEM_8) return true;
        if (key == VK_OEM_PLUS || key == VK_OEM_COMMA ||
            key == VK_OEM_MINUS || key == VK_OEM_PERIOD ||
            key == VK_OEM_102) return true;
        return false;
    }

    LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp) {
        if (code == HC_ACTION &&
            (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) &&
            IsTypingKey(reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp)->vkCode)) {
            const bool control = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
            if (!control && !alt && !win && g_main)
                PostMessageW(g_main, WM_APP_HIDE_FOR_TYPING, 0, 0);
        }
        return CallNextHookEx(g_keyboardHook, code, wp, lp);
    }

    void EnableStartup() {
        wchar_t exe[MAX_PATH]{};
        if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
        HKEY key{};
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
            std::wstring command = L"\"" + std::wstring(exe) + L"\"";
            RegSetValueExW(key, L"QuickClip", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(command.c_str()),
                static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(key);
        }
    }

    void AddTrayIcon() {
        g_tray.cbSize = sizeof(g_tray); g_tray.hWnd = g_main; g_tray.uID = kTrayId;
        g_tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP; g_tray.uCallbackMessage = WM_TRAY;
        g_tray.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_QUICKCLIP));
        wcscpy_s(g_tray.szTip, L"QuickClip"); Shell_NotifyIconW(NIM_ADD, &g_tray);
    }

    LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_CREATE: {
            AddClipboardFormatListener(hwnd);
            g_lastTarget = GetForegroundWindow();
            g_foregroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                nullptr, ForegroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

            const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (SUCCEEDED(comResult)) g_comInitialized = true;
            if (SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE) {
                const HRESULT automationResult = CoCreateInstance(
                    CLSID_CUIAutomation,
                    nullptr,
                    CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(&g_automation)
                );

                if (FAILED(automationResult)) {
                    g_automation = nullptr;
                }
            }
            HINSTANCE module = GetModuleHandleW(nullptr);
            g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, module, 0);
            g_keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, module, 0);

            EnableStartup();
            RegisterHotKey(hwnd, kHotkeyId, MOD_CONTROL | MOD_ALT, 'V');
            AddTrayIcon();
            return 0;
        }
        case WM_PAINT: DrawMain(hwnd); return 0;
        case WM_CLIPBOARDUPDATE: CaptureTextClipboard(); return 0;
        case WM_APP_CHECK_TEXT_CONTEXT:
            KillTimer(hwnd, kContextTimerId);
            SetTimer(hwnd, kContextTimerId, 90, nullptr);
            return 0;
        case WM_APP_HIDE_FOR_TYPING:
            if (!g_manualMode && IsWindowVisible(hwnd)) HideToolbarAndHistory();
            return 0;
        case WM_TIMER:
            if (wp == kContextTimerId) {
                KillTimer(hwnd, kContextTimerId);
                if (!g_manualMode) {
                    if (FocusIsTextContext(g_pendingWasDrag, g_pendingCursor)) {
                        ShowToolbarNearCursor(g_pendingCursor);
                    }
                    else if (IsWindowVisible(hwnd)) {
                        // The user clicked elsewhere or finished a selection outside
                        // a supported text control: dismiss the temporary toolbar.
                        HideToolbarAndHistory();
                    }
                }
                return 0;
            }
            break;
        case WM_HOTKEY:
            if (wp == kHotkeyId) ToggleToolbar();
            return 0;
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED: RepaintTheme(); return 0;
        case WM_EXITSIZEMOVE: SaveWindowPosition(); return 0;
        case WM_NCHITTEST:
            // Keep the entire client area available to our custom drag/click logic.
            return HTCLIENT;
        case WM_LBUTTONDOWN: {
            g_mouseDown = true;
            g_dragging = false;
            g_dragStartScreen = POINT{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &g_dragStartScreen);
            RECT windowRect{};
            GetWindowRect(hwnd, &windowRect);
            g_windowStart = POINT{ windowRect.left, windowRect.top };
            SetCapture(hwnd);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (g_mouseDown && (wp & MK_LBUTTON)) {
                POINT current{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ClientToScreen(hwnd, &current);
                const int dx = current.x - g_dragStartScreen.x;
                const int dy = current.y - g_dragStartScreen.y;
                if (!g_dragging && (abs(dx) >= 3 || abs(dy) >= 3)) g_dragging = true;
                if (g_dragging) {
                    SetWindowPos(hwnd, HWND_TOPMOST, g_windowStart.x + dx, g_windowStart.y + dy,
                        0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                }
                return 0;
            }
            POINT point{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            int hovered = ButtonAtPoint(point);
            if (g_historyOpen && point.y >= kWindowHeight + 155 && point.y < kWindowHeight + 180) {
                if (point.x >= 8 && point.x < 88) hovered = 5;
                else if (point.x >= 111 && point.x < 182) hovered = 6;
            }
            const int historyHovered = HistoryItemAtPoint(point);
            if (hovered != g_hoveredButton || historyHovered != g_historyHovered) {
                g_hoveredButton = hovered;
                g_historyHovered = historyHovered;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tracking{ sizeof(tracking), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tracking);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_hoveredButton != -1 || g_historyHovered != -1) {
                g_hoveredButton = -1;
                g_historyHovered = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP: {
            if (g_mouseDown) {
                g_mouseDown = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (!g_dragging) {
                    POINT point{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                    const int button = ButtonAtPoint(point);
                    if (g_historyOpen && point.y >= kWindowHeight + 155 && point.y < kWindowHeight + 180) {
                        if (point.x >= 8 && point.x < 88) {
                            g_items.clear(); g_historyScroll = 0; g_historySelected = -1;
                            SaveHistory(); InvalidateRect(hwnd, nullptr, TRUE);
                        }
                        else if (point.x >= 111 && point.x < 182) {
                            ToggleHistory();
                        }
                    }
                    else if (g_historyOpen && point.y >= kWindowHeight) {
                        const int index = HistoryItemAtPoint(point);
                        if (index >= 0) {
                            g_historySelected = index;
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    else {
                        switch (button) {
                        case 0: SendShortcut('X'); break;
                        case 1: SendShortcut('C'); break;
                        case 2: SendShortcut('V'); break;
                        case 3: ToggleHistory(); break;
                        case 4: g_manualMode = false; HideToolbarAndHistory(); break;
                        default: break;
                        }
                    }
                }
                else {
                    SaveWindowPosition();
                }
                g_dragging = false;
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            POINT point{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            const int index = HistoryItemAtPoint(point);
            if (index >= 0) PasteHistoryItem(index);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (g_historyOpen) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                const int maxScroll = (std::max)(0, static_cast<int>(g_items.size()) - 5);
                if (delta < 0) g_historyScroll = (std::min)(maxScroll, g_historyScroll + 1);
                else if (delta > 0) g_historyScroll = (std::max)(0, g_historyScroll - 1);
                g_historyHovered = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_TRAY:
            if (lp == WM_LBUTTONUP || lp == WM_RBUTTONUP) ToggleToolbar();
            return 0;
        case WM_CLOSE:
            g_manualMode = false;
            HideToolbarAndHistory();
            return 0;
        case WM_DESTROY:
            RemoveClipboardFormatListener(hwnd); UnregisterHotKey(hwnd, kHotkeyId);
            if (g_foregroundHook) UnhookWinEvent(g_foregroundHook);
            if (g_mouseHook) UnhookWindowsHookEx(g_mouseHook);
            if (g_keyboardHook) UnhookWindowsHookEx(g_keyboardHook);
            if (g_automation) { g_automation->Release(); g_automation = nullptr; }
            if (g_comInitialized) CoUninitialize();
            Shell_NotifyIconW(NIM_DELETE, &g_tray);
            PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    bool RegisterWindowClass(HINSTANCE instance, const wchar_t* name, WNDPROC proc, HBRUSH brush) {
        WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = proc; wc.hInstance = instance;
        wc.lpszClassName = name; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = brush; wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_QUICKCLIP),
            IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
        wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_QUICKCLIP),
            IMAGE_ICON, 16, 16, LR_SHARED));
        return RegisterClassExW(&wc) != 0;
    }
}

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    const std::wstring dataDirectory = GetDataDirectory();
    g_historyPath = dataDirectory + L"\\history.dat";
    g_positionPath = dataDirectory + L"\\position.ini";
    LoadHistory();
    RegisterWindowClass(instance, kClassName, MainProc, nullptr);
    POINT initialPosition = LoadWindowPosition();
    // Start in automatic mode, hidden. Text interaction or the hotkey can show it.
    g_main = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"QuickClip", WS_POPUP | WS_CLIPCHILDREN,
        initialPosition.x, initialPosition.y, kWindowWidth, kWindowHeight, nullptr, nullptr, instance, nullptr);
    if (!g_main) return 1;
    SetWindowPos(g_main, HWND_TOPMOST, initialPosition.x, initialPosition.y, kWindowWidth, kWindowHeight,
        SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    RepaintTheme();
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    return static_cast<int>(message.wParam);
}
