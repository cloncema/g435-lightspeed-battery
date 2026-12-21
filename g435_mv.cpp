// g435_mv.cpp — напряжение батареи Logitech G435 (LIGHTSPEED, 046d:0acb)
// в уведомлении Windows. Файлов не создаёт; чтение прерывает звук на ~0,6 с.
//
// HID 0xFFC0 -> загрузчик Realtek (06 01 03) -> GET_CONNECT_STATUS ->
// GET_BATTERY; при мусоре режима 0 — SET_MODE 1 и повтор. Выход (06 08 03)
// выполняется всегда, даже при ошибке.
//
// Сборка (MinGW):
//   g++ -std=c++17 -Os -mwindows -static -s -fno-exceptions -fno-rtti
//       -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-ident
//       -ffunction-sections -fdata-sections -Wl,--gc-sections
//       -o g435_mv.exe g435_mv.cpp -lsetupapi -lhid -lshell32
// MSVC: cl /EHsc /O1 /utf-8 g435_mv.cpp /link /SUBSYSTEM:WINDOWS shell32.lib setupapi.lib hid.lib

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <shellapi.h>
#include <setupapi.h>
#include <winioctl.h>
extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}
#include <cstring>

#ifndef IOCTL_HID_GET_FEATURE
#define IOCTL_HID_GET_FEATURE CTL_CODE(FILE_DEVICE_KEYBOARD, 100, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#endif

namespace {

enum : DWORD { IN_LEN = 8, OUT_LEN = 515, FEAT_LEN = 64 };
enum IoMode { IO_READ, IO_WRITE, IO_FEATURE };
constexpr BYTE REPORT_ID = 6;

// Одна overlapped-операция с таймаутом: чтение/запись отчёта или GET_FEATURE.
// Возвращает число байт или -1 при ошибке/таймауте.
int xio(HANDLE h, IoMode mode, void* buf, DWORD len, DWORD ms) {
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return -1;

    DWORD n = 0;
    BOOL ok;
    if (mode == IO_READ)
        ok = ReadFile(h, buf, len, &n, &ov);
    else if (mode == IO_WRITE)
        ok = WriteFile(h, buf, len, &n, &ov);
    else
        ok = DeviceIoControl(h, IOCTL_HID_GET_FEATURE, buf, len, buf, len, &n, &ov);

    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, ms) == WAIT_OBJECT_0) {
            ok = GetOverlappedResult(h, &ov, &n, FALSE);
        } else {
            CancelIoEx(h, &ov);
            DWORD ignored = 0;
            GetOverlappedResult(h, &ov, &ignored, TRUE);
            ok = FALSE;
        }
    }
    CloseHandle(ov.hEvent);
    return ok ? static_cast<int>(n) : -1;
}

struct Dongle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Dongle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

bool open_dongle(Dongle& d) {
    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;

    bool found = false;
    for (DWORD i = 0; !found; ++i) {
        SP_DEVICE_INTERFACE_DATA iface = {};
        iface.cbSize = sizeof(iface);
        if (!SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &iface)) break;

        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        if (need == 0 || need > 2048) continue;

        alignas(SP_DEVICE_INTERFACE_DETAIL_DATA_W) BYTE storage[2048];
        auto* pd = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage);
        pd->cbSize = sizeof(*pd);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, pd, need, nullptr, nullptr))
            continue;

        HANDLE h = CreateFileW(pd->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attr = {};
        attr.Size = sizeof(attr);
        PHIDP_PREPARSED_DATA pp = nullptr;
        HIDP_CAPS caps = {};
        bool ok = HidD_GetAttributes(h, &attr) &&
                  attr.VendorID == 0x046d && attr.ProductID == 0x0acb &&
                  HidD_GetPreparsedData(h, &pp) &&
                  HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS &&
                  caps.UsagePage == 0xffc0 &&
                  caps.InputReportByteLength == IN_LEN &&
                  caps.OutputReportByteLength == OUT_LEN &&
                  caps.FeatureReportByteLength == FEAT_LEN;
        if (pp) HidD_FreePreparsedData(pp);

        if (ok) {
            d.h = h;
            found = true;
        } else {
            CloseHandle(h);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

using Parser = bool (*)(const BYTE* buf, int n, void* ctx);

struct Session {
    Dongle& d;
    BYTE seq = 1;

    explicit Session(Dongle& dev) : d(dev) {}
    ~Session() {
        BYTE ack = 0;
        bridge(0x08, 0x03, nullptr, 0, &ack); // выход из загрузчика — всегда
    }

    // Сообщение Realtek-мостику: [06 op0 op1 тело...], ACK — входной отчёт с ID 6.
    bool bridge(BYTE op0, BYTE op1, const BYTE* body, WORD blen, BYTE* ack) {
        BYTE out[OUT_LEN] = {};
        out[0] = REPORT_ID;
        out[1] = op0;
        out[2] = op1;
        if (blen) memcpy(out + 3, body, blen);
        if (xio(d.h, IO_WRITE, out, OUT_LEN, 800) != OUT_LEN) return false;

        const ULONGLONG end = GetTickCount64() + 800;
        BYTE in[IN_LEN];
        while (GetTickCount64() < end) {
            int n = xio(d.h, IO_READ, in, IN_LEN,
                        static_cast<DWORD>(end - GetTickCount64()));
            if (n < 0) return false;
            if (n >= 2 && in[0] == REPORT_ID) {
                if (ack) *ack = in[1];
                return true;
            }
        }
        return false;
    }

    void drain() {
        for (int i = 0; i < 16; ++i) {
            BYTE b[FEAT_LEN] = {REPORT_ID};
            int n = xio(d.h, IO_FEATURE, b, FEAT_LEN, 300);
            if (n < 2 || b[1] == 0xff) break;
        }
    }

    bool enter_bootloader() {
        BYTE ack = 0;
        if (!bridge(0x01, 0x03, nullptr, 0, &ack)) return false;
        drain();
        return true;
    }

    // Отправляет PA-команду и опрашивает feature-отчёты, пока parse не вернёт true.
    bool query(BYTE cat, BYTE len, const BYTE* payload, WORD plen,
               Parser parse, void* ctx) {
        BYTE cmd[64] = {0x50, 0x41, cat, seq, len};
        seq = static_cast<BYTE>(seq % 127 + 1);
        memcpy(cmd + 5, payload, plen);
        const WORD clen = static_cast<WORD>(5 + plen);

        BYTE body[66] = {static_cast<BYTE>(clen & 0xff),
                         static_cast<BYTE>(clen >> 8)};
        memcpy(body + 2, cmd, clen);

        BYTE ack = 0;
        if (!bridge(0x04, 0x03, body, static_cast<WORD>(clen + 2), &ack))
            return false;

        const ULONGLONG end = GetTickCount64() + 1500;
        while (GetTickCount64() < end) {
            BYTE b[FEAT_LEN] = {REPORT_ID};
            int n = xio(d.h, IO_FEATURE, b, FEAT_LEN, 300);
            if (n < 0) return false;
            if (n >= 2 && b[1] != 0xff) {
                if (parse(b, n, ctx)) return true;
                continue;
            }
            Sleep(30);
        }
        return false;
    }
};

struct RemoteState {
    BYTE cmd;
    BYTE value;
};

// Ответ беспроводной категории: "02 00 <cmd> <value>".
bool parse_remote_status(const BYTE* b, int n, void* ctx) {
    auto* r = static_cast<RemoteState*>(ctx);
    for (int i = 0; i + 3 < n; ++i) {
        if (b[i] == 0x02 && b[i + 1] == 0x00 && b[i + 2] == r->cmd) {
            r->value = b[i + 3];
            return true;
        }
    }
    return false;
}

// Ответ GET_BATTERY: "07 00 06 <seq|80> 00 <мВ lo> <мВ hi>".
bool parse_battery(const BYTE* b, int n, void* ctx) {
    for (int i = 0; i + 6 < n; ++i) {
        if (b[i] == 0x07 && b[i + 1] == 0x00 && b[i + 2] == 0x06 &&
            (b[i + 3] & 0x80) != 0 && b[i + 4] == 0x00) {
            *static_cast<WORD*>(ctx) =
                static_cast<WORD>(b[i + 5] | (b[i + 6] << 8));
            return true;
        }
    }
    return false;
}

bool parse_anything(const BYTE*, int, void*) { return true; }
bool plausible_voltage(WORD mv) { return mv >= 2500 && mv <= 4600; }

enum class ReadResult { Ok, HeadsetOff, NoReply };

ReadResult read_voltage(Dongle& d, WORD& mv) {
    Session s(d);
    if (!s.enter_bootloader()) return ReadResult::NoReply;

    // GET_BATTERY нельзя слать первым — донгл может зависнуть. Сначала связь.
    RemoteState conn = {0xe3, 0xff};
    if (!s.query(0x0e, 1, &conn.cmd, 1, parse_remote_status, &conn))
        return ReadResult::NoReply;
    if (conn.value == 0) return ReadResult::HeadsetOff;

    static const BYTE get_batt[2] = {0x00, 0x31};
    WORD raw = 0;
    if (s.query(0x06, 1, get_batt, 2, parse_battery, &raw) && plausible_voltage(raw)) {
        mv = raw;
        return ReadResult::Ok;
    }

    // В режиме 0 донгл отвечает сам мусором (105/210 мВ) — ставим режим 1.
    static const BYTE mode1[2] = {0xe1, 0x01};
    if (!s.query(0x0e, 2, mode1, 2, parse_anything, nullptr))
        return ReadResult::NoReply;
    if (s.query(0x06, 1, get_batt, 2, parse_battery, &raw) && plausible_voltage(raw)) {
        mv = raw;
        return ReadResult::Ok;
    }
    return ReadResult::NoReply;
}

// Всплывающее уведомление через временную иконку в трее.
void show_notification(HINSTANCE inst, const wchar_t* title,
                       const wchar_t* text, bool warning) {
    static const wchar_t* cls = L"G435NotifyWnd";
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.lpszClassName = cls;
    RegisterClassW(&wc);

    // Скрытое окно нужно как владелец иконки.
    HWND w = CreateWindowExW(0, cls, L"G435", WS_OVERLAPPED, 0, 0, 0, 0,
                             nullptr, nullptr, inst, nullptr);
    if (!w) return;

    NOTIFYICONDATAW ni = {};
    ni.cbSize = sizeof(ni);
    ni.hWnd = w;
    ni.uID = 1;
    ni.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    ni.uCallbackMessage = WM_APP + 1;
    ni.hIcon = LoadIconW(nullptr, warning ? IDI_WARNING : IDI_INFORMATION);
    lstrcpynW(ni.szTip, title, ARRAYSIZE(ni.szTip));

    if (!Shell_NotifyIconW(NIM_ADD, &ni)) {
        DestroyWindow(w);
        return;
    }

    NOTIFYICONDATAW info = {};
    info.cbSize = sizeof(info);
    info.hWnd = w;
    info.uID = 1;
    info.uFlags = NIF_INFO;
    lstrcpynW(info.szInfoTitle, title, ARRAYSIZE(info.szInfoTitle));
    lstrcpynW(info.szInfo, text, ARRAYSIZE(info.szInfo));
    info.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
    info.uTimeout = 5000;
    Shell_NotifyIconW(NIM_MODIFY, &info);

    for (const ULONGLONG end = GetTickCount64() + 6000; GetTickCount64() < end;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(50);
    }

    Shell_NotifyIconW(NIM_DELETE, &ni);
    DestroyWindow(w);
}

} // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    Dongle dongle;
    WORD mv = 0;
    const wchar_t* error = nullptr;

    if (!open_dongle(dongle)) {
        error = L"донгл 046d:0acb не найден";
    } else {
        switch (read_voltage(dongle, mv)) {
        case ReadResult::Ok: break;
        case ReadResult::HeadsetOff:
            error = L"наушники выключены или не подключены";
            break;
        case ReadResult::NoReply:
            error = L"не удалось прочитать напряжение";
            break;
        }
    }

    if (error) {
        show_notification(inst, L"Logitech G435 — ошибка", error, true);
        return 1;
    }

    wchar_t text[32];
    wsprintfW(text, L"%u mV", static_cast<unsigned>(mv));
    show_notification(inst, L"Logitech G435", text, false);
    return 0;
}
