// BonDriver_FZ2 -- I-O DATA GV-MVP/FZ2 (04BB:0541) with RAM-resident CFW.
//
// The device is driven through WinUSB (install the WinUSB driver for
// VID_04BB&PID_0541 with Zadig; see README.md).  On open, if the CFW does
// not answer IDENTIFY, the FRC1 container placed next to this DLL
// (frc1-fz2.frc) is installed into RAM only: nothing is written to
// non-volatile storage, and unplugging the device restores the stock
// loader.  On close the stream is stopped (STOP) and the CFW is left
// resident in RAM; reopening starts from an IDENTIFY check.
//
// Output TS is MULTI2-scrambled as broadcast.  Decoding is left to a
// B-CAS decoder downstream (e.g. a B25 decoder in the host application).
//
// Tuning: terrestrial physical channels 13..62 (473143 + 6000*(ch-13) kHz),
// Sony SMT-MJ111 front end via the CFW I2CXFER command (addr 0x18),
// FE power bits poked before tuning.  These sequences were measured on
// real hardware (see fz2.json).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tchar.h>
#include <winusb.h>
#include <setupapi.h>
#include <initguid.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <cmath>
#include <chrono>
#include "IBonDriver.h"

namespace {

// ---- device constants (fz2.json, measured) -------------------------------
constexpr uint16_t kVid = 0x04BB, kPid = 0x0541;
constexpr uint32_t kStaging = 0x000C4620;   // selene staging buffer
constexpr uint32_t kHook = 0x000EA6FC;
constexpr uint8_t  kEpTs = 0x81;            // bulk IN carrying TS bursts
constexpr int      kChMin = 13, kChMax = 62;

// FRQ1 commands used here
constexpr uint32_t CMD_IDENTIFY = 0x10, CMD_START = 0x11, CMD_STOP = 0x12;
constexpr uint32_t CMD_STREAM = 0x30, CMD_PEEK = 0x40, CMD_POKE = 0x41;
constexpr uint32_t CMD_I2CXFER = 0x46;

uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);  p[3] = uint8_t(v);
}
// TC90522-family terrestrial CNR curve (the approximation long used for
// PT1/PT2/PT3 signal display): raw is the 24-bit counter at demod
// registers 0x8B..0x8D.  Returns C/N in dB, 0 when there is no reading.
double cnrDb(uint32_t raw) {
    if (raw == 0) return 0.0;
    double x = (1130911733.0 - 10.0 * std::log10(double(raw)) * 16777216.0)
               / 4.0 / 4194304.0;
    double y = x * (0.25 - 1.0/64 + 1.0/256 + 1.0/512 - 1.0/1024
                    + 1.0/2048 + 1.0/4096) - 16.0;
    y = x * y + 398.0;
    y = x * y + 5491.0;
    y = x * y + 30965.0;
    double db = y / 10000.0;
    return db < 0.0 ? 0.0 : (db > 45.0 ? 45.0 : db);
}
uint32_t crc32(const uint8_t *p, size_t n, uint32_t crc = 0) {
    crc = ~crc;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & uint32_t(-int32_t(crc & 1)));
    }
    return ~crc;
}

// ---- WinUSB transport ------------------------------------------------------
// Interface GUIDs searched, in order: this project's INF GUID and the
// libusb-win32 GUID that Zadig's WinUSB installation registers.
DEFINE_GUID(GUID_FZ2, 0xe134d3b6, 0x844f, 0x4318, 0xa7, 0x83, 0x4d, 0x72, 0xd8, 0x35, 0xd7, 0x35);
DEFINE_GUID(GUID_LIBUSB, 0xa5dcbf10, 0x6530, 0x11d2, 0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed);

struct Usb {
    HANDLE file = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    uint8_t epTs = kEpTs;

    bool open() {
        const GUID *guids[] = { &GUID_FZ2, &GUID_LIBUSB };
        for (const GUID *g : guids) {
            HDEVINFO set = SetupDiGetClassDevsW(g, nullptr, nullptr,
                                                DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
            if (set == INVALID_HANDLE_VALUE) continue;
            for (DWORD i = 0;; i++) {
                SP_DEVICE_INTERFACE_DATA ifd{};
                ifd.cbSize = sizeof(ifd);
                if (!SetupDiEnumDeviceInterfaces(set, nullptr, g, i, &ifd)) break;
                DWORD need = 0;
                SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
                if (need < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
                std::vector<uint8_t> buf(need);
                auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buf.data());
                detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, nullptr))
                    continue;
                std::wstring path = detail->DevicePath;
                for (auto &c : path) c = towlower(c);
                if (path.find(L"vid_04bb") == std::wstring::npos ||
                    path.find(L"pid_0541") == std::wstring::npos)
                    continue;
                file = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                if (file == INVALID_HANDLE_VALUE) continue;
                if (!WinUsb_Initialize(file, &winusb)) { close(); continue; }
                // Bound control transfers: without a timeout a hung
                // dispatch would block CloseTuner (and the host app)
                // forever.  Frames answer in milliseconds; 5 s is ample.
                ULONG ctlTimeout = 5000;
                WinUsb_SetPipePolicy(winusb, 0x00, PIPE_TRANSFER_TIMEOUT,
                                     sizeof(ctlTimeout), &ctlTimeout);
                SetupDiDestroyDeviceInfoList(set);
                findTsPipe();
                return true;
            }
            SetupDiDestroyDeviceInfoList(set);
        }
        return false;
    }
    void findTsPipe() {
        USB_INTERFACE_DESCRIPTOR id{};
        if (!WinUsb_QueryInterfaceSettings(winusb, 0, &id)) return;
        uint8_t firstBulkIn = 0;
        for (int i = 0; i < id.bNumEndpoints; i++) {
            WINUSB_PIPE_INFORMATION pi{};
            if (!WinUsb_QueryPipe(winusb, 0, uint8_t(i), &pi)) continue;
            if (pi.PipeType == UsbdPipeTypeBulk && (pi.PipeId & 0x80)) {
                if (!firstBulkIn) firstBulkIn = pi.PipeId;
                if (pi.PipeId == kEpTs) { epTs = kEpTs; return; }
            }
        }
        if (firstBulkIn) epTs = firstBulkIn;
    }
    void close() {
        bulkTimeoutMs = 0;
        if (winusb) { WinUsb_Free(winusb); winusb = nullptr; }
        if (file != INVALID_HANDLE_VALUE) { CloseHandle(file); file = INVALID_HANDLE_VALUE; }
    }
    // Vendor window request 0xBC: wValue = ((addr>>16)<<8)|subop, wIndex = addr&0xFFFF.
    bool xfer(uint8_t dir, uint32_t addr, unsigned subop, uint8_t *data, uint16_t len) {
        for (int t = 0; t < 4; t++) {
            WINUSB_SETUP_PACKET sp{};
            sp.RequestType = dir;
            sp.Request = 0xBC;
            sp.Value = uint16_t((((addr >> 16) & 0xFF) << 8) | subop);
            sp.Index = uint16_t(addr & 0xFFFF);
            sp.Length = len;
            ULONG moved = 0;
            if (WinUsb_ControlTransfer(winusb, sp, data, len, &moved, nullptr) &&
                moved == len)
                return true;
            // A timeout may mean the frame already ran; resending a
            // dispatch could run it twice.  A vanished device or a bad
            // handle will not heal either.  Retry only the rest.
            DWORD err = GetLastError();
            if (err == ERROR_SEM_TIMEOUT || err == ERROR_DEVICE_NOT_CONNECTED ||
                err == ERROR_INVALID_HANDLE || (err == ERROR_NOT_FOUND && t >= 2))
                break;
            Sleep(50 * (t + 1));
        }
        return false;
    }
    bool readMem(uint32_t addr, uint8_t *buf, uint32_t n) {   // <=32B chunks
        while (n) {
            uint32_t k = n < 32 ? n : 32;
            if (!xfer(0xC0, addr, 0, buf, uint16_t(k))) return false;
            addr += k; buf += k; n -= k;
        }
        return true;
    }
    bool writeMem(uint32_t addr, const uint8_t *buf, uint32_t n) {  // <=64B, 4-aligned blocks
        uint8_t tmp[64];
        while (n) {
            uint32_t k = n < 64 ? n : 64;
            if ((addr & 3) == 0 && k >= 4) k &= ~3u;
            else if (k > 2) k = 2;
            memcpy(tmp, buf, k);
            if (!xfer(0x40, addr, 0, tmp, uint16_t(k))) return false;
            addr += k; buf += k; n -= k;
        }
        return true;
    }
    // 64-byte staging dispatch (sub-opcode 0xC1) + read-back.
    bool dispatch(const uint8_t out[64], uint8_t in[64]) {
        uint8_t packet[64];
        memcpy(packet, out, 64);
        if (!xfer(0x40, kStaging, 0xC1, packet, 64)) return false;
        return readMem(kStaging, in, 64);
    }
    unsigned bulkTimeoutMs = 0;
    // Bulk IN; returns bytes read, 0 on timeout, -1 on error.
    int bulkIn(uint8_t *buf, int len, unsigned timeoutMs) {
        ULONG moved = 0;
        if (bulkTimeoutMs != timeoutMs) {
            ULONG t = timeoutMs;
            WinUsb_SetPipePolicy(winusb, epTs, PIPE_TRANSFER_TIMEOUT,
                                 sizeof(t), &t);
            bulkTimeoutMs = timeoutMs;
        }
        if (WinUsb_ReadPipe(winusb, epTs, buf, ULONG(len), &moved, nullptr))
            return int(moved);
        if (GetLastError() == ERROR_SEM_TIMEOUT) return int(moved);
        return moved ? int(moved) : -1;
    }
};

// ---- CFW (FRQ1) client -----------------------------------------------------
struct Cfw {
    Usb &usb;
    uint32_t seq = 0;
    std::mutex mtx;   // staging buffer is single: serialise every frame
    explicit Cfw(Usb &u) : usb(u) {}

    // Returns firmware status (1 = OK, negative = error), or INT32_MIN on
    // transport failure / silence (no CFW answering).
    int32_t call(uint32_t cmd, uint32_t a0, uint32_t a1,
                 const uint8_t *data, size_t n, uint8_t reply[64]) {
        std::lock_guard<std::mutex> lock(mtx);
        uint8_t req[64] = {};
        ++seq;
        put32(req + 0x00, 0x46525131u);           // 'FRQ1'
        put32(req + 0x04, seq);
        put32(req + 0x08, cmd);
        put32(req + 0x0C, 0);                     // PENDING
        put32(req + 0x10, a0);
        put32(req + 0x14, a1);
        if (data && n) memcpy(req + 0x18, data, n > 40 ? 40 : n);
        if (!usb.dispatch(req, reply)) return INT32_MIN;
        if (be32(reply + 0x00) != 0x46525131u ||
            be32(reply + 0x08) != cmd ||
            be32(reply + 0x04) != seq ||
            int32_t(be32(reply + 0x0C)) == 0)
            return INT32_MIN;                     // silence / echo
        return int32_t(be32(reply + 0x0C));
    }
    bool identify() {
        uint8_t r[64];
        if (call(CMD_IDENTIFY, 0, 0, nullptr, 0, r) != 1) return false;
        const uint8_t *d = r + 0x18;
        if (be32(d + 0x04) != 0x46523031u) return false;          // 'FR01'
        uint32_t board = be32(d + 0x08);
        return board == 0 || board == (uint32_t(kVid) << 16 | kPid);
    }
    bool i2c(const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn) {
        uint8_t rep[64];
        uint32_t arg = 0x18 | (wn << 8) | (rn << 16);
        if (call(CMD_I2CXFER, arg, 0, w, wn, rep) != 1) return false;
        if (rn) memcpy(r, rep + 0x18, rn);
        return true;
    }
    bool dw(uint8_t reg, uint8_t v) { uint8_t w[2] = {reg, v}; return i2c(w, 2, nullptr, 0); }
    bool dr(uint8_t reg, uint8_t *v) { return i2c(&reg, 1, v, 1); }
    bool drn(uint8_t reg, uint8_t *v, unsigned n) { return i2c(&reg, 1, v, n); }
    bool dmod(uint8_t reg, uint8_t clear, uint8_t set) {
        uint8_t v; return dr(reg, &v) && dw(reg, uint8_t((v & ~clear) | set));
    }
    bool tw(uint8_t reg, uint8_t v) {
        uint8_t w[4] = {0xFE, 0xC0, reg, v}; return i2c(w, 4, nullptr, 0);
    }
    bool peek(uint32_t addr, uint32_t *out) {
        uint8_t r[64];
        if (call(CMD_PEEK, addr, 1, nullptr, 0, r) != 1) return false;
        *out = be32(r + 0x18 + 8);
        return true;
    }
    bool poke(uint32_t addr, uint32_t v) {
        uint8_t d[4], r[64];
        put32(d, v);
        return call(CMD_POKE, addr, 0, d, 4, r) == 1;
    }
};

// ---- FRC1 container install (RAM only) -------------------------------------
bool installFrc1(Usb &usb, const std::vector<uint8_t> &blob) {
    if (blob.size() < 64 || memcmp(blob.data(), "FRC1", 4) != 0) return false;
    auto field = [&](size_t off) { return be32(blob.data() + off); };
    if (field(0x04) != 1 || field(0x0C) != blob.size()) return false;
    uint32_t storedCrc = field(0x14);
    uint32_t crc = crc32(blob.data(), 0x14);
    const uint8_t zero[4] = {};
    crc = crc32(zero, 4, crc);
    crc = crc32(blob.data() + 0x18, blob.size() - 0x18, crc);
    if (crc != storedCrc) return false;

    uint32_t targetOff = field(0x18), targetCount = field(0x1C);
    uint32_t segOff = field(0x20), segCount = field(0x24);
    if (targetCount < 1 || targetCount > 64 || segCount > 256 ||
        uint64_t(targetOff) + uint64_t(targetCount) * 64 > blob.size() ||
        uint64_t(segOff) + uint64_t(segCount) * 32 > blob.size())
        return false;
    // Pick the target matching this device.
    const uint8_t *t = nullptr;
    for (uint32_t i = 0; i < targetCount; i++) {
        const uint8_t *p = blob.data() + targetOff + i * 64;
        if (be32(p + 0x00) == kVid && be32(p + 0x04) == kPid) { t = p; break; }
    }
    if (!t) return false;
    uint32_t hook = be32(t + 0x08), hookCrc = be32(t + 0x10);
    uint32_t entry = be32(t + 0x18), state = be32(t + 0x2C);
    uint32_t loaderBase = be32(t + 0x30), loaderBytes = be32(t + 0x34);
    uint32_t loaderCrc = be32(t + 0x38);
    if (be32(t + 0x0C) != 8 || entry >= 0x100000) return false;
    if (loaderBytes == 0 || loaderBytes > 0x100000 ||
        uint64_t(loaderBase) + loaderBytes > 0x1000000)
        return false;

    // Already installed (hook holds this container's stub)?  Then there
    // is nothing to write; the caller re-checks IDENTIFY.  Without this,
    // a transient IDENTIFY failure would make install refuse its own
    // hook fingerprint and the open would fail unrecoverably.
    {
        uint8_t stub[8] = {0x9B, uint8_t((((entry >> 16) & 0xF) << 4) | 12),
                           uint8_t(entry >> 8), uint8_t(entry),
                           0x97, 0x0C, 0x9F, 0xA0};
        uint8_t cur[8];
        if (usb.readMem(hook, cur, 8) && memcmp(cur, stub, 8) == 0)
            return true;
    }

    uint8_t buf[4];
    if (!usb.readMem(state, buf, 4) || be32(buf) != 0) return false;  // container booted
    uint8_t vendorHook[8];
    if (!usb.readMem(hook, vendorHook, 8) || crc32(vendorHook, 8) != hookCrc)
        return false;   // unknown loader: refuse to touch it
    if (loaderCrc) {
        std::vector<uint8_t> image(loaderBytes);
        if (!usb.readMem(loaderBase, image.data(), loaderBytes)) return false;
        if (hook >= loaderBase && hook + 8 <= loaderBase + loaderBytes)
            memcpy(image.data() + (hook - loaderBase), vendorHook, 8);
        if (crc32(image.data(), loaderBytes) != loaderCrc) return false;
    }
    for (uint32_t i = 0; i < segCount; i++) {
        const uint8_t *s = blob.data() + segOff + i * 32;
        uint32_t addr = be32(s + 0x00), bytes = be32(s + 0x04);
        uint32_t off = be32(s + 0x08), scrc = be32(s + 0x0C);
        if (bytes > 0x100000 || uint64_t(addr) + bytes > 0x1000000 ||
            uint64_t(off) + bytes > blob.size() ||
            crc32(blob.data() + off, bytes) != scrc)
            return false;
        if (!usb.writeMem(addr, blob.data() + off, bytes)) return false;
        std::vector<uint8_t> back(bytes);
        if (!usb.readMem(addr, back.data(), bytes) ||
            memcmp(back.data(), blob.data() + off, bytes) != 0)
            return false;
    }
    // Hook last: ldi:20 #entry,r12 ; jmp @r12 ; nop
    uint8_t stub[8] = {0x9B, uint8_t((((entry >> 16) & 0xF) << 4) | 12),
                       uint8_t(entry >> 8), uint8_t(entry),
                       0x97, 0x0C, 0x9F, 0xA0};
    if (!usb.writeMem(hook, stub, 8)) return false;
    uint8_t back[8];
    return usb.readMem(hook, back, 8) && memcmp(back, stub, 8) == 0;
}

std::wstring dllDir() {
    wchar_t path[MAX_PATH];
    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&dllDir), &mod);
    GetModuleFileNameW(mod, path, MAX_PATH);
    std::wstring s = path;
    size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : s.substr(0, pos);
}

bool loadFrc1(std::vector<uint8_t> &out) {
    // BonDriver_FZ2.ini: [FZ2] FrcPath=...  (default: frc1-fz2.frc beside DLL)
    wchar_t iniPath[MAX_PATH], frcPath[MAX_PATH];
    swprintf(iniPath, MAX_PATH, L"%s\\BonDriver_FZ2.ini", dllDir().c_str());
    GetPrivateProfileStringW(L"FZ2", L"FrcPath", L"frc1-fz2.frc",
                             frcPath, MAX_PATH, iniPath);
    std::wstring full = frcPath;
    if (full.empty()) full = L"frc1-fz2.frc";
    if (full.find(L':') == std::wstring::npos && full[0] != L'\\')
        full = dllDir() + L"\\" + full;
    HANDLE f = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD size = GetFileSize(f, nullptr);
    if (size == INVALID_FILE_SIZE || size < 64 || size > 16 * 1024 * 1024) {
        CloseHandle(f);
        return false;
    }
    out.resize(size);
    DWORD got = 0;
    BOOL ok = ReadFile(f, out.data(), size, &got, nullptr);
    CloseHandle(f);
    return ok && got == size;
}

}  // namespace

class CBonDriverFZ2 : public IBonDriver2 {
public:
    CBonDriverFZ2() : cfw_(usb_) {}
    ~CBonDriverFZ2() override { CloseTuner(); }

    const BOOL OpenTuner() override {
        std::lock_guard<std::mutex> lock(stateMtx_);
        return openLocked() ? TRUE : FALSE;
    }
    void CloseTuner() override {
        std::lock_guard<std::mutex> lock(stateMtx_);
        closeLocked();
    }
    const BOOL SetChannel(const BYTE bCh) override {
        int phys = (bCh >= kChMin && bCh <= kChMax) ? bCh : kChMin + bCh;
        return tune(phys) ? TRUE : FALSE;
    }
    const BOOL SetChannel(const DWORD dwSpace, const DWORD dwChannel) override {
        if (dwSpace != 0) return FALSE;
        int phys = dwChannel < DWORD(kChMax - kChMin + 1)
                       ? kChMin + int(dwChannel) : int(dwChannel);
        return tune(phys) ? TRUE : FALSE;
    }
    // C/N in dB, read live from the demodulator CNR counter
    // (registers 0x8B..0x8D) through the CFW I2C path, throttled to
    // one hardware read per 500 ms.  0 when not tuned / not locked.
    const float GetSignalLevel() override {
        if (!opened_ || curChannel_ == 0xFFFFFFFF) return 0.0f;
        auto now = std::chrono::steady_clock::now();
        if (now - lastSignalRead_ < std::chrono::milliseconds(500))
            return signalDb_;
        lastSignalRead_ = now;
        uint8_t s;
        if (!cfw_.dr(0x80, &s) || (s & 0x28) != 0) {
            signalDb_ = 0.0f;
            return signalDb_;
        }
        uint8_t cn[3];
        if (!cfw_.drn(0x8B, cn, 3)) return signalDb_;
        uint32_t raw = (uint32_t(cn[0]) << 16) | (uint32_t(cn[1]) << 8) | cn[2];
        signalDb_ = float(cnrDb(raw));
        return signalDb_;
    }
    const DWORD WaitTsStream(const DWORD dwTimeOut = 0) override {
        std::unique_lock<std::mutex> lock(qmtx_);
        if (dwTimeOut == 0)
            qcv_.wait(lock, [&] { return !queue_.empty() || !streaming_; });
        else
            qcv_.wait_for(lock, std::chrono::milliseconds(dwTimeOut),
                          [&] { return !queue_.empty() || !streaming_; });
        return DWORD(queue_.size());
    }
    const DWORD GetReadyCount() override {
        std::lock_guard<std::mutex> lock(qmtx_);
        return DWORD(queue_.size());
    }
    const BOOL GetTsStream(BYTE *pDst, DWORD *pdwSize, DWORD *pdwRemain) override {
        if (!pDst || !pdwSize) return FALSE;
        std::lock_guard<std::mutex> lock(qmtx_);
        if (queue_.empty()) { *pdwSize = 0; if (pdwRemain) *pdwRemain = 0; return FALSE; }
        auto chunk = std::move(queue_.front());
        queue_.pop_front();
        memcpy(pDst, chunk.data(), chunk.size());
        *pdwSize = DWORD(chunk.size());
        if (pdwRemain) *pdwRemain = DWORD(queue_.size());
        return TRUE;
    }
    const BOOL GetTsStream(BYTE **ppDst, DWORD *pdwSize, DWORD *pdwRemain) override {
        if (!ppDst || !pdwSize) return FALSE;
        std::lock_guard<std::mutex> lock(qmtx_);
        if (queue_.empty()) { *pdwSize = 0; if (pdwRemain) *pdwRemain = 0; return FALSE; }
        cur_ = std::move(queue_.front());
        queue_.pop_front();
        *ppDst = cur_.data();
        *pdwSize = DWORD(cur_.size());
        if (pdwRemain) *pdwRemain = DWORD(queue_.size());
        return TRUE;
    }
    void PurgeTsStream() override {
        std::lock_guard<std::mutex> lock(qmtx_);
        queue_.clear();
        cur_.clear();
    }
    void Release() override { delete this; }

    LPCTSTR GetTunerName() override { return TEXT("GV-MVP/FZ2 (CFW)"); }
    const BOOL IsTunerOpening() override { return opened_ ? TRUE : FALSE; }
    LPCTSTR EnumTuningSpace(const DWORD dwSpace) override {
        return dwSpace == 0 ? TEXT("Terrestrial") : nullptr;
    }
    LPCTSTR EnumChannelName(const DWORD dwSpace, const DWORD dwChannel) override {
        if (dwSpace != 0 || dwChannel >= DWORD(kChMax - kChMin + 1)) return nullptr;
        // Precomputed, stable strings: "13ch (473MHz)" .. "62ch (767MHz)".
        static const std::vector<std::basic_string<TCHAR>> names = [] {
            std::vector<std::basic_string<TCHAR>> v;
            for (int ch = kChMin; ch <= kChMax; ch++) {
                TCHAR buf[32];
                _stprintf(buf, TEXT("%dch (%dMHz)"), ch,
                          (473143 + 6000 * (ch - kChMin) + 500) / 1000);
                v.emplace_back(buf);
            }
            return v;
        }();
        return names[dwChannel].c_str();
    }
    const DWORD GetCurSpace() override { return curSpace_; }
    const DWORD GetCurChannel() override { return curChannel_; }

private:
    bool identifyRetry() {
        for (int i = 0; i < 3; i++) {
            if (cfw_.identify()) return true;
            Sleep(200);
        }
        return false;
    }
    bool openLocked() {
        if (opened_) return true;
        if (!usb_.open()) return false;
        if (!identifyRetry()) {
            std::vector<uint8_t> blob;
            // RAM-only install; a no-op if this build is already in.
            if (!loadFrc1(blob) || !installFrc1(usb_, blob) ||
                !identifyRetry()) {
                usb_.close();
                return false;
            }
        }
        opened_ = true;
        return true;
    }
    void stopCfw() {
        uint8_t r[64];
        for (int i = 0; i < 3; i++) {
            if (cfw_.call(CMD_STOP, 0, 0, nullptr, 0, r) == 1) return;
            Sleep(100 * (i + 1));
        }
    }
    void closeLocked() {
        stopStream();
        if (opened_)
            stopCfw();          // CFW stays resident in RAM
        usb_.close();
        opened_ = false;
        curSpace_ = 0xFFFFFFFF;
        curChannel_ = 0xFFFFFFFF;
        signalDb_ = 0.0f;
        PurgeTsStream();
    }
    bool tune(int phys) {
        std::lock_guard<std::mutex> lock(stateMtx_);
        if (phys < kChMin || phys > kChMax) return false;
        if (!opened_ && !openLocked()) return false;
        for (int attempt = 0; attempt < 2; attempt++) {
            if (attempt > 0) Sleep(300);
            if (tuneOnce(phys)) return true;
            stopStream();
            stopCfw();          // leave no half-started stream behind
        }
        curSpace_ = 0xFFFFFFFF;
        curChannel_ = 0xFFFFFFFF;
        signalDb_ = 0.0f;
        return false;
    }
    bool tuneOnce(int phys) {
        stopStream();
        stopCfw();              // clear any previous stream state
        uint8_t r[64];
        if (cfw_.call(CMD_START, 0, 0, nullptr, 0, r) != 1) return false;
        // FE power (measured): OR the upper halves.
        const struct { uint32_t addr, orv; } pw[] = {
            {0x00F10018, 0x03FF0000}, {0x00F10014, 0x02F40000}};
        for (auto &p : pw) {
            uint32_t old;
            if (!cfw_.peek(p.addr, &old) || !cfw_.poke(p.addr, old | p.orv))
                return false;
        }
        Sleep(500);
        uint8_t v;
        if (!cfw_.dr(0x03, &v)) return false;
        uint8_t rst[3] = {0xFE, 0xC0, 0xFF};
        if (!cfw_.i2c(rst, 3, nullptr, 0)) return false;
        Sleep(50);
        static const uint8_t mods[][3] = {
            {0x11,7,6},{0x12,7,4},{0x13,7,3},{0x14,0,0x40},{0x16,3,0},
            {0x30,8,0},{0x31,2,0},{0x34,0x20,0},{0x1C,0x40,0}};
        for (auto &m : mods) if (!cfw_.dmod(m[0], m[1], m[2])) return false;
        if (!cfw_.tw(0x02, 0x02) || !cfw_.tw(0x01, 0x01)) return false;
        static const uint8_t mods2[][3] = {{0x1E,0x14,0},{0x1F,0x50,0},{0x75,0,8}};
        for (auto &m : mods2) if (!cfw_.dmod(m[0], m[1], m[2])) return false;
        unsigned khz = 473143 + 6000 * (phys - kChMin);
        unsigned n = (khz * 64 + 500) / 1000 & 0xFFFF;
        if (!cfw_.tw(0x0D, uint8_t(n)) || !cfw_.tw(0x0E, uint8_t(n >> 8)) ||
            !cfw_.tw(0x0F, 1) || !cfw_.dw(0x01, 0x40))
            return false;
        bool locked = false;
        int held = 0, badPolls = 0;
        for (int i = 0; i < 30 && !locked; i++) {
            Sleep(200);
            uint8_t s, q, t;
            if (!cfw_.dr(0x80, &s) || !cfw_.dr(0xB0, &q) || !cfw_.dr(0x96, &t)) {
                if (++badPolls >= 3) return false;
                held = 0;
                continue;
            }
            badPolls = 0;
            bool now = (s & 0x28) == 0 && (q & 0xF) >= 8 && (t & 0xE0) != 0;
            held = now ? held + 1 : 0;
            locked = held >= 2;   // lock must hold, not just flicker
        }
        if (!locked) { signalDb_ = 0.0f; return false; }
        curSpace_ = 0;
        curChannel_ = DWORD(phys - kChMin);
        lastSignalRead_ = std::chrono::steady_clock::time_point{};
        GetSignalLevel();   // prime the C/N reading
        startStream();
        return true;
    }
    void startStream() {
        stopStream();
        PurgeTsStream();
        streaming_ = true;
        thread_ = std::thread([this] { streamLoop(); });
    }
    void stopStream() {
        streaming_ = false;
        if (thread_.joinable()) thread_.join();
        qcv_.notify_all();
    }
    void streamLoop() {
        std::vector<uint8_t> chunk(16384);
        int streamFails = 0;
        auto lastByte = std::chrono::steady_clock::now();
        while (streaming_) {
            uint8_t r[64];
            int32_t st = cfw_.call(CMD_STREAM, 32, 0, nullptr, 0, r);
            if (st != 1) {
                // A lost frame or brief capture hiccup should not kill
                // the stream; a persistent failure should, so the host
                // sees the tuner stop instead of hanging on no data.
                if (++streamFails > 5) break;
                Sleep(200);
                continue;
            }
            streamFails = 0;
            // Drain whatever the bursts put on the bulk IN endpoint.
            for (;;) {
                int got = usb_.bulkIn(chunk.data(), int(chunk.size()), 200);
                if (got < 0) { streaming_ = false; break; }
                if (got > 0) {
                    lastByte = std::chrono::steady_clock::now();
                    {
                        std::lock_guard<std::mutex> lock(qmtx_);
                        if (queue_.size() < 512)   // ~8MB ceiling, drop beyond
                            queue_.emplace_back(chunk.begin(), chunk.begin() + got);
                    }
                    qcv_.notify_all();
                }
                if (got == 0) break;
            }
            if (std::chrono::steady_clock::now() - lastByte >
                std::chrono::seconds(5))
                break;          // tuned but nothing arriving: give up
        }
        streaming_ = false;
        qcv_.notify_all();
    }

    Usb usb_;
    Cfw cfw_;
    std::mutex stateMtx_;       // serialises open / close / tune
    std::atomic<bool> opened_{false};
    DWORD curSpace_ = 0xFFFFFFFF;
    DWORD curChannel_ = 0xFFFFFFFF;
    float signalDb_ = 0.0f;
    std::chrono::steady_clock::time_point lastSignalRead_{};
    std::atomic<bool> streaming_{false};
    std::thread thread_;
    std::mutex qmtx_;
    std::condition_variable qcv_;
    std::deque<std::vector<uint8_t>> queue_;
    std::vector<uint8_t> cur_;
};

extern "C" __declspec(dllexport) IBonDriver *CreateBonDriver()
{
    return new CBonDriverFZ2();
}
