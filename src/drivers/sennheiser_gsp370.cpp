// EPOS | Sennheiser GSP 370 wireless headset over its GSA 370 dongle (1395:009A).
//
// The dongle's HID interface (3) only carries media keys; battery telemetry goes over its
// USB CDC ACM virtual COM port (interface 4) at 921600 8N1 using Bluetooth HCI vendor frames:
//   request: 01 9C FC 00
//   reply:   04 0E <len> 01 9C FC <status> <percent>
//   status:  0x00 = online (percent 0..100), 0x0C = headset switched off / out of range.
// Protocol from HeadsetControl (sennheiser_gsp370.hpp, Linux-only there); hardware-verified on Windows.
#include "drivers.h"

#include <setupapi.h>
#include <initguid.h>
#include <devguid.h>

#include <cwctype>
#include <string>
#include <vector>

namespace {

constexpr USHORT kVid = 0x1395, kPid = 0x009A;
constexpr BYTE kOpcodeBattery = 0x9C;
constexpr BYTE kStatusOk = 0x00;
constexpr BYTE kStatusOff = 0x0C;
constexpr ULONGLONG kOnlineIntervalMs = 3 * 60 * 1000;

std::vector<std::wstring> FindPorts() {
    std::vector<std::wstring> out;
    HDEVINFO di = SetupDiGetClassDevsW(&GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (di == INVALID_HANDLE_VALUE) return out;
    SP_DEVINFO_DATA dd{ sizeof(dd) };
    for (DWORD i = 0; SetupDiEnumDeviceInfo(di, i, &dd); i++) {
        wchar_t inst[512];
        if (!SetupDiGetDeviceInstanceIdW(di, &dd, inst, 512, nullptr)) continue;
        std::wstring id = inst;
        for (auto& ch : id) ch = towupper(ch);
        if (id.find(L"VID_1395&PID_009A") == std::wstring::npos) continue;
        HKEY k = SetupDiOpenDevRegKey(di, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (k == INVALID_HANDLE_VALUE) continue;
        wchar_t name[32] = {};
        DWORD sz = sizeof(name) - sizeof(wchar_t), type = 0;
        if (RegQueryValueExW(k, L"PortName", nullptr, &type, (BYTE*)name, &sz) == ERROR_SUCCESS && type == REG_SZ)
            out.push_back(name);
        RegCloseKey(k);
    }
    SetupDiDestroyDeviceInfoList(di);
    return out;
}

int ParseReply(const std::vector<BYTE>& buf, int& percent) {
    constexpr size_t kHeader = 6;
    for (size_t i = 0; i + kHeader < buf.size(); ++i) {
        if (buf[i] != 0x04 || buf[i + 1] != 0x0E || buf[i + 3] != 0x01 ||
            buf[i + 4] != kOpcodeBattery || buf[i + 5] != 0xFC)
            continue;
        size_t paramLen = buf[i + 2];
        size_t end = i + 3 + paramLen;
        if (paramLen < 4 || end > buf.size()) return -1;
        BYTE status = buf[i + 6];
        if (status == kStatusOff) return 0;
        if (status == kStatusOk && end - (i + 6) >= 2 && buf[i + 7] <= 100) {
            percent = buf[i + 7];
            return 1;
        }
        return -1;
    }
    return -1;
}

int QueryPort(const std::wstring& port, int& percent) {
    HANDLE h = CreateFileW((L"\\\\.\\" + port).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DCB dcb{ sizeof(dcb) };
    GetCommState(h, &dcb);
    dcb.BaudRate = 921600;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fOutxCtsFlow = dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fOutX = dcb.fInX = FALSE;
    COMMTIMEOUTS to{};
    to.ReadIntervalTimeout = 50;
    to.ReadTotalTimeoutConstant = 200;
    to.WriteTotalTimeoutConstant = 300;
    bool ok = SetCommState(h, &dcb) && SetCommTimeouts(h, &to);
    if (!ok) {
        CloseHandle(h);
        return -1;
    }
    Sleep(500);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
    Sleep(100);
    const BYTE req[4] = { 0x01, kOpcodeBattery, 0xFC, 0x00 };
    DWORD n = 0;
    if (!WriteFile(h, req, sizeof(req), &n, nullptr) || n != sizeof(req)) {
        CloseHandle(h);
        return -1;
    }
    std::vector<BYTE> buf;
    int result = -1;
    ULONGLONG end = GetTickCount64() + 2000;
    while (result < 0 && (LONGLONG)end - (LONGLONG)GetTickCount64() > 0 && buf.size() < 4096) {
        BYTE chunk[128];
        if (!ReadFile(h, chunk, sizeof(chunk), &n, nullptr)) break;
        if (n > 0) {
            buf.insert(buf.end(), chunk, chunk + n);
            result = ParseReply(buf, percent);
        }
    }
    CloseHandle(h);
    return result;
}

struct State {
    ULONGLONG lastAsk = 0;
    int lastPercent = -1;
};

}  // namespace

void PollSennheiserGsp370(PollContext& ctx) {
    static State st;
    if (ctx.Find(kVid, kPid, [](const HidColl&) { return true; }).empty()) {
        st = State();
        return;
    }
    if (ctx.IsClaimed(kVid, kPid)) return;
    const ULONGLONG now = GetTickCount64();
    if (st.lastPercent >= 0 && st.lastAsk && now - st.lastAsk < kOnlineIntervalMs) {
        DeviceStatus s;
        s.key = L"sennheiser:gsp370";
        s.name = L"Sennheiser GSP 370";
        s.kind = DeviceKind::Headset;
        s.via = L"2.4 GHz receiver";
        s.graceSec = 300;
        s.percent = Clamp100(st.lastPercent);
        s.connected = true;
        ctx.Add(s, kVid, kPid);
        return;
    }
    for (const std::wstring& port : FindPorts()) {
        int percent = -1;
        int res = QueryPort(port, percent);
        if (res < 0) continue;
        DeviceStatus s;
        s.key = L"sennheiser:gsp370";
        s.name = L"Sennheiser GSP 370";
        s.kind = DeviceKind::Headset;
        s.via = L"2.4 GHz receiver";
        s.graceSec = 300;
        if (res == 1) {
            st.lastAsk = now;
            st.lastPercent = percent;
            s.percent = Clamp100(percent);
            s.connected = true;
        } else {
            st = State();
            s.connected = false;
        }
        ctx.Add(s, kVid, kPid);
        return;
    }
}
