#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"
#include "combase.h"

LONG RegisterAsioDriver(CLSID clsid, char *szdllname, char *szregname, char *szasiodesc, char *szthreadmodel);
LONG UnregisterAsioDriver(CLSID clsid, char *szdllname, char *szregname);

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "dsound.lib")

// {F9D6B5E8-1A67-4C4D-9E86-AD39F7B465F2}
static const GUID CLSID_SegaYm2612Asio = { 0xf9d6b5e8, 0x1a67, 0x4c4d, { 0x9e, 0x86, 0xad, 0x39, 0xf7, 0xb4, 0x65, 0xf2 } };
#define SEGA_NAME      "Sega Genesis YM2612 ASIO"
#define SEGA_CLSID_STR "{F9D6B5E8-1A67-4C4D-9E86-AD39F7B465F2}"

struct SegaCfg {
    long   bufferSize;
    double sampleRate;
    bool   lockRate;
    bool   pendingReset;
    bool   ym9BitDac;       // 9-bit YM2612 DAC quantization
    bool   ladderDistort;   // Authentic YM2612 zero-crossing ladder effect
    bool   halfClock26k;    // False = 53.2 kHz YM2612 clock, True = 26.6 kHz grit
    int    consoleFilter;   // 0=Bypass, 1=Model 1 VA2 (4.8kHz Warm), 2=Model 2 (11.5kHz)
    float  peakL;
    float  peakR;
};

SegaCfg g_Cfg = { 256, 44100.0, false, false, true, true, false, 1, 0.0f, 0.0f };
class SegaYm2612Asio;
SegaYm2612Asio* g_pDrv = NULL;
void OpenAsioConsole();

// Yamaha YM2612 9-Bit Ladder DAC + Model 1 / Model 2 Analog Stage
struct SegaDspEngine {
    double phase;
    float  heldL, heldR;
    float  lp1L, lp1R, lp2L, lp2R;

    void reset() {
        phase = 0.0;
        heldL = heldR = lp1L = lp1R = lp2L = lp2R = 0.0f;
    }

    float quantizeYm2612(float x) {
        if (x > 1.0f) x = 1.0f; if (x < -1.0f) x = -1.0f;
        // 9-bit signed DAC (-256..+255)
        float q = floorf(x * 255.0f + 0.5f) / 255.0f;
        // Authentic YM2612 "Ladder Effect" zero-crossing step offset
        if (g_Cfg.ladderDistort && fabsf(x) > 0.0005f) {
            float ladderStep = 0.014f;
            q += (x >= 0.0f) ? ladderStep : -ladderStep;
        }
        if (q > 1.0f) q = 1.0f; if (q < -1.0f) q = -1.0f;
        return q;
    }

    void process(long* inL, long* inR, short* pcm, long frames, double hostSr) {
        double targetSr = g_Cfg.halfClock26k ? 26633.0 : 53267.0;
        double step = targetSr / hostSr;
        if (step > 1.0) step = 1.0;

        float fc = (g_Cfg.consoleFilter == 1) ? 4800.0f : 11500.0f;
        float a = 1.0f - expf(-6.2831853f * fc / (float)hostSr);
        float pkL = 0.0f, pkR = 0.0f;

        for (long i = 0; i < frames; ++i) {
            float fl = inL ? ((float)inL[i] / 2147483648.0f) : 0.0f;
            float fr = inR ? ((float)inR[i] / 2147483648.0f) : 0.0f;

            // Gentle Model 1 bass warmth boost
            if (g_Cfg.consoleFilter == 1) { fl *= 1.08f; fr *= 1.08f; }

            if (g_Cfg.ym9BitDac) {
                if (g_Cfg.halfClock26k) {
                    phase += step;
                    if (phase >= 1.0) {
                        phase -= 1.0;
                        heldL = quantizeYm2612(fl);
                        heldR = quantizeYm2612(fr);
                    }
                    fl = heldL; fr = heldR;
                } else {
                    fl = quantizeYm2612(fl);
                    fr = quantizeYm2612(fr);
                }
            }

            if (g_Cfg.consoleFilter > 0) {
                lp1L += a * (fl - lp1L); lp1R += a * (fr - lp1R);
                if (g_Cfg.consoleFilter == 1) {
                    // 2-pole warm Model 1 VA2 low-pass
                    lp2L += a * (lp1L - lp2L); lp2R += a * (lp1R - lp2R);
                    fl = lp2L; fr = lp2R;
                } else {
                    fl = lp1L; fr = lp1R;
                }
            }

            if (fabsf(fl) > pkL) pkL = fabsf(fl);
            if (fabsf(fr) > pkR) pkR = fabsf(fr);
            if (fl > 1.0f) fl = 1.0f; if (fl < -1.0f) fl = -1.0f;
            if (fr > 1.0f) fr = 1.0f; if (fr < -1.0f) fr = -1.0f;
            pcm[i * 2]     = (short)(fl * 32767.0f);
            pcm[i * 2 + 1] = (short)(fr * 32767.0f);
        }
        g_Cfg.peakL = pkL * 0.5f + g_Cfg.peakL * 0.5f;
        g_Cfg.peakR = pkR * 0.5f + g_Cfg.peakR * 0.5f;
    }
};
class SegaYm2612Asio : public IASIO, public CUnknown {
public:
    SegaYm2612Asio(LPUNKNOWN pUnk, HRESULT* phr)
        : CUnknown(TEXT(SEGA_NAME), pUnk, phr), running_(false), hThread_(NULL), ready_(false), bufIdx_(0), pos_(0) {
        memset(&cb_, 0, sizeof(cb_));
        for (int i = 0; i < 2; ++i) out_[i][0] = out_[i][1] = in_[i][0] = in_[i][1] = NULL;
        dsp_.reset();
        g_pDrv = this;
        if (phr) *phr = S_OK;
    }
    virtual ~SegaYm2612Asio() { stop(); disposeBuffers(); }

    ASIOCallbacks cb_;
    DECLARE_IUNKNOWN
    STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void** ppv) {
        if (IsEqualIID(riid, CLSID_SegaYm2612Asio)) return GetInterface(static_cast<IASIO*>(this), ppv);
        return CUnknown::NonDelegatingQueryInterface(riid, ppv);
    }

    static CUnknown* CreateInstance(LPUNKNOWN pUnk, HRESULT* phr) { return new SegaYm2612Asio(pUnk, phr); }

    virtual ASIOBool init(void*) { timeBeginPeriod(1); return ASIOTrue; }
    virtual void getDriverName(char* n) { strcpy(n, SEGA_NAME); }
    virtual long getDriverVersion() { return 100; }
    virtual void getErrorMessage(char* s) { strcpy(s, "OK"); }
    virtual ASIOError getChannels(long* i, long* o) { *i = 2; *o = 2; return ASE_OK; }
    virtual ASIOError getLatencies(long* i, long* o) { *i = g_Cfg.bufferSize; *o = g_Cfg.bufferSize * 2; return ASE_OK; }
    virtual ASIOError getBufferSize(long* mn, long* mx, long* pr, long* gr) { *mn = 64; *mx = 2048; *pr = g_Cfg.bufferSize; *gr = 0; return ASE_OK; }
    virtual ASIOError canSampleRate(ASIOSampleRate sr) { return (sr == 44100.0 || sr == 48000.0) ? ASE_OK : ASE_NoClock; }
    virtual ASIOError getSampleRate(ASIOSampleRate* sr) { *sr = g_Cfg.sampleRate; return ASE_OK; }
    virtual ASIOError setSampleRate(ASIOSampleRate sr) {
        if (canSampleRate(sr) != ASE_OK) return ASE_NoClock;
        if (g_Cfg.lockRate) { g_Cfg.lockRate = false; return ASE_OK; }
        g_Cfg.sampleRate = sr;
        return ASE_OK;
    }
    virtual ASIOError getClockSources(ASIOClockSource* c, long* n) {
        c[0].index = 0; c[0].associatedChannel = -1; c[0].associatedGroup = -1;
        c[0].isCurrentSource = ASIOTrue; strcpy(c[0].name, "Yamaha YM2612 7.67MHz Clock"); *n = 1; return ASE_OK;
    }
    virtual ASIOError setClockSource(long r) { return (r == 0) ? ASE_OK : ASE_InvalidParameter; }
    virtual ASIOError getSamplePosition(ASIOSamples* s, ASIOTimeStamp* t) {
        unsigned __int64 p = pos_;
        s->hi = (unsigned long)(p >> 32); s->lo = (unsigned long)(p & 0xFFFFFFFF);
        unsigned __int64 ns = (unsigned __int64)timeGetTime() * 1000000ULL;
        t->hi = (unsigned long)(ns >> 32); t->lo = (unsigned long)(ns & 0xFFFFFFFF);
        return ASE_OK;
    }
    virtual ASIOError getChannelInfo(ASIOChannelInfo* info) {
        if (info->channel < 0 || info->channel > 1) return ASE_InvalidParameter;
        info->isActive = ASIOTrue; info->channelGroup = 0; info->type = ASIOSTInt32LSB;
        sprintf(info->name, info->isInput ? "Genesis In %d" : (info->channel == 0 ? "YM2612 Out L" : "YM2612 Out R"), info->channel + 1);
        return ASE_OK;
    }
    virtual ASIOError createBuffers(ASIOBufferInfo* infos, long numCh, long bufSz, ASIOCallbacks* cb) {
        disposeBuffers();
        if (bufSz >= 64 && bufSz <= 2048) g_Cfg.bufferSize = bufSz;
        cb_ = *cb;
        for (int ch = 0; ch < 2; ++ch) {
            in_[ch][0]  = (long*)calloc(g_Cfg.bufferSize, sizeof(long)); in_[ch][1]  = (long*)calloc(g_Cfg.bufferSize, sizeof(long));
            out_[ch][0] = (long*)calloc(g_Cfg.bufferSize, sizeof(long)); out_[ch][1] = (long*)calloc(g_Cfg.bufferSize, sizeof(long));
        }
        for (long i = 0; i < numCh; ++i) {
            int ch = infos[i].channelNum & 1;
            if (infos[i].isInput) { infos[i].buffers[0] = in_[ch][0]; infos[i].buffers[1] = in_[ch][1]; }
            else { infos[i].buffers[0] = out_[ch][0]; infos[i].buffers[1] = out_[ch][1]; }
        }
        ready_ = true; return ASE_OK;
    }
    virtual ASIOError disposeBuffers() {
        stop();
        for (int ch = 0; ch < 2; ++ch) for (int b = 0; b < 2; ++b) {
            if (in_[ch][b])  { free(in_[ch][b]);  in_[ch][b]  = NULL; }
            if (out_[ch][b]) { free(out_[ch][b]); out_[ch][b] = NULL; }
        }
        ready_ = false; return ASE_OK;
    }
    virtual ASIOError controlPanel() { OpenAsioConsole(); return ASE_OK; }
    virtual ASIOError future(long, void*) { return ASE_InvalidParameter; }
    virtual ASIOError outputReady() { return ASE_OK; }
    virtual ASIOError start() {
        if (!ready_ || running_) return ASE_OK;
        dsp_.reset(); running_ = true; pos_ = 0; bufIdx_ = 0;
        DWORD tid = 0; hThread_ = CreateThread(NULL, 0, ThreadProc, this, 0, &tid);
        if (hThread_) SetThreadPriority(hThread_, THREAD_PRIORITY_TIME_CRITICAL);
        return ASE_OK;
    }
    virtual ASIOError stop() {
        if (!running_) return ASE_OK;
        running_ = false;
        if (hThread_) { WaitForSingleObject(hThread_, 500); CloseHandle(hThread_); hThread_ = NULL; }
        return ASE_OK;
    }

private:
    static DWORD WINAPI ThreadProc(LPVOID p) { ((SegaYm2612Asio*)p)->Run(); return 0; }
    void Run() {
        long bs = g_Cfg.bufferSize;
        DWORD blockBytes = (DWORD)(bs * 4);
        DWORD dsBytes = (DWORD)(g_Cfg.sampleRate * 4);
        if (dsBytes < blockBytes * 4) dsBytes = blockBytes * 4;

        LPDIRECTSOUND8 pDS = NULL; LPDIRECTSOUNDBUFFER pDSB = NULL;
        if (DirectSoundCreate8(NULL, &pDS, NULL) == DS_OK && pDS) {
            pDS->SetCooperativeLevel(GetDesktopWindow(), DSSCL_PRIORITY);
            WAVEFORMATEX wfx = { WAVE_FORMAT_PCM, 2, (DWORD)g_Cfg.sampleRate, (DWORD)g_Cfg.sampleRate * 4, 4, 16, 0 };
            DSBUFFERDESC dsd = { sizeof(DSBUFFERDESC), DSBCAPS_GLOBALFOCUS | DSBCAPS_GETCURRENTPOSITION2, dsBytes, 0, &wfx };
            if (pDS->CreateSoundBuffer(&dsd, &pDSB, NULL) == DS_OK && pDSB) {
                void *z1 = NULL, *z2 = NULL; DWORD zb1 = 0, zb2 = 0;
                if (pDSB->Lock(0, dsBytes, &z1, &zb1, &z2, &zb2, 0) == DS_OK) {
                    memset(z1, 0, zb1); if (z2) memset(z2, 0, zb2);
                    pDSB->Unlock(z1, zb1, z2, zb2);
                }
                pDSB->Play(0, 0, DSBPLAY_LOOPING);
            }
        }

        ASIOTime timeInfo;
        memset(&timeInfo, 0, sizeof(timeInfo));
        timeInfo.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
        timeInfo.timeInfo.sampleRate = g_Cfg.sampleRate;

        short pcm[8192];
        DWORD wrPos = 0;
        bool startedWrite = false;

        while (running_) {
            if (cb_.bufferSwitchTimeInfo) {
                unsigned __int64 p = pos_;
                unsigned __int64 ns = (unsigned __int64)timeGetTime() * 1000000ULL;
                timeInfo.timeInfo.samplePosition.hi = (unsigned long)(p >> 32);
                timeInfo.timeInfo.samplePosition.lo = (unsigned long)(p & 0xFFFFFFFF);
                timeInfo.timeInfo.systemTime.hi = (unsigned long)(ns >> 32);
                timeInfo.timeInfo.systemTime.lo = (unsigned long)(ns & 0xFFFFFFFF);
                cb_.bufferSwitchTimeInfo(&timeInfo, bufIdx_, ASIOTrue);
            } else if (cb_.bufferSwitch) {
                cb_.bufferSwitch(bufIdx_, ASIOTrue);
            }

            if (g_Cfg.pendingReset) {
                g_Cfg.pendingReset = false;
                if (cb_.asioMessage) cb_.asioMessage(kAsioResetRequest, 0, NULL, NULL);
                break;
            }

            dsp_.process(out_[0][bufIdx_], out_[1][bufIdx_], pcm, bs, g_Cfg.sampleRate);

            if (pDSB) {
                DWORD pPos = 0, sWr = 0;
                pDSB->GetCurrentPosition(&pPos, &sWr);
                DWORD leadBytes = (DWORD)(g_Cfg.sampleRate * 4 / 30);
                if (leadBytes < blockBytes * 3) leadBytes = blockBytes * 3;
                if (!startedWrite) { wrPos = (pPos + leadBytes) % dsBytes; startedWrite = true; }
                DWORD dist = (wrPos >= pPos) ? (wrPos - pPos) : (dsBytes - pPos + wrPos);
                if (dist < blockBytes * 2) wrPos = (pPos + leadBytes) % dsBytes;

                void *p1 = NULL, *p2 = NULL; DWORD b1 = 0, b2 = 0;
                if (pDSB->Lock(wrPos, blockBytes, &p1, &b1, &p2, &b2, 0) == DS_OK) {
                    memcpy(p1, pcm, b1); if (p2 && b2 > 0) memcpy(p2, ((char*)pcm) + b1, b2);
                    pDSB->Unlock(p1, b1, p2, b2);
                    wrPos = (wrPos + blockBytes) % dsBytes;
                }
                while (running_) {
                    pDSB->GetCurrentPosition(&pPos, &sWr);
                    DWORD ahead = (wrPos >= pPos) ? (wrPos - pPos) : (dsBytes - pPos + wrPos);
                    if (ahead <= leadBytes || ahead > dsBytes / 2) break;
                    Sleep(1);
                }
            }
            bufIdx_ ^= 1; pos_ += bs;
        }
        if (pDSB) { pDSB->Stop(); pDSB->Release(); } if (pDS) pDS->Release();
    }

    volatile bool running_; HANDLE hThread_; bool ready_;
    long bufIdx_; volatile unsigned __int64 pos_;
    SegaDspEngine dsp_;
    long *in_[2][2], *out_[2][2];
};

static HWND g_hCtlWnd = NULL;
static void CtlFill(HDC dc, int x, int y, int w, int h, COLORREF c) { RECT r = { x, y, x + w, y + h }; HBRUSH b = CreateSolidBrush(c); FillRect(dc, &r, b); DeleteObject(b); }
static void CtlBox(HDC dc, int x, int y, int w, int h, COLORREF c) { RECT r = { x, y, x + w, y + h }; HBRUSH b = CreateSolidBrush(c); FrameRect(dc, &r, b); DeleteObject(b); }

static void PaintConsole(HWND hWnd, HDC hdc) {
    RECT rc; GetClientRect(hWnd, &rc); int w = rc.right, h = rc.bottom;
    HDC mem = CreateCompatibleDC(hdc); HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h); HGDIOBJ old = SelectObject(mem, bmp); SetBkMode(mem, TRANSPARENT);
    HFONT fB = CreateFontA(14, 0, 0, 0, FW_BOLD, 0, 0, 0, ANSI_CHARSET, 0, 0, DEFAULT_QUALITY, 0, "Tahoma");
    HFONT fS = CreateFontA(11, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET, 0, 0, DEFAULT_QUALITY, 0, "Tahoma");

    // 1989 Sega Genesis Matte Black + Sega Blue Header
    CtlFill(mem, 0, 0, w, h, RGB(20, 22, 28)); CtlBox(mem, 0, 0, w, h, RGB(24, 108, 214));
    CtlFill(mem, 12, 10, w - 24, 34, RGB(16, 84, 184));
    SelectObject(mem, fB); SetTextColor(mem, RGB(242, 248, 255));
    TextOutA(mem, 20, 19, "SEGA GENESIS // YAMAHA YM2612 + SN76489 ASIO", 44);
    CtlFill(mem, w - 34, 21, 12, 12, RGB(235, 35, 35)); // Classic Red Genesis Power LED

    SelectObject(mem, fS);
    const char* fltNames[3] = { "Console Amp: BYPASS", "Amp: Model 1 VA2 (4.8kHz)", "Amp: Model 2 (11.5kHz)" };
    const char* btns[4] = {
        g_Cfg.ym9BitDac ? "YM2612 9-Bit DAC: ON" : "YM2612 9-Bit DAC: OFF",
        g_Cfg.ladderDistort ? "Ladder Distortion: ON" : "Ladder Distortion: OFF",
        g_Cfg.halfClock26k ? "YM Clock: 26.6 kHz" : "YM Clock: 53.2 kHz",
        fltNames[g_Cfg.consoleFilter % 3]
    };
    bool lit[4] = { g_Cfg.ym9BitDac, g_Cfg.ladderDistort, g_Cfg.halfClock26k, g_Cfg.consoleFilter > 0 };
    for (int i = 0; i < 4; ++i) {
        int bx = 12 + (i % 2) * 234, by = 54 + (i / 2) * 38;
        CtlFill(mem, bx, by, 226, 30, lit[i] ? RGB(22, 96, 196) : RGB(36, 40, 50));
        CtlBox(mem, bx, by, 226, 30, RGB(58, 146, 245));
        SetTextColor(mem, RGB(240, 246, 255));
        TextOutA(mem, bx + 14, by + 9, btns[i], (int)strlen(btns[i]));
    }

    const long sizes[6] = { 64, 128, 256, 512, 1024, 2048 };
    for (int i = 0; i < 6; ++i) {
        int bx = 12 + i * 77; bool sel = (g_Cfg.bufferSize == sizes[i]);
        CtlFill(mem, bx, 134, 71, 26, sel ? RGB(204, 38, 48) : RGB(36, 40, 50));
        CtlBox(mem, bx, 134, 71, 26, RGB(70, 82, 104));
        SetTextColor(mem, RGB(240, 246, 255));
        char bs[16]; sprintf(bs, "%ld smp", sizes[i]); TextOutA(mem, bx + 12, 140, bs, (int)strlen(bs));
    }

    CtlFill(mem, 12, 170, 462, 10, RGB(12, 14, 18)); CtlFill(mem, 12, 184, 462, 10, RGB(12, 14, 18));
    int mL = (int)(g_Cfg.peakL * 462.0f); if (mL > 462) mL = 462;
    int mR = (int)(g_Cfg.peakR * 462.0f); if (mR > 462) mR = 462;
    CtlFill(mem, 12, 170, mL, 10, RGB(46, 156, 255));
    CtlFill(mem, 12, 184, mR, 10, RGB(46, 156, 255));

    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY); DeleteObject(fB); DeleteObject(fS); SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem);
}

static LRESULT CALLBACK ConsoleWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER) { InvalidateRect(hWnd, NULL, FALSE); return 0; }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_LBUTTONDOWN) {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        const long sizes[6] = { 64, 128, 256, 512, 1024, 2048 };
        if (y >= 54 && y <= 122) {
            int col = (x - 12) / 234, row = (y - 54) / 38, idx = row * 2 + col;
            if (idx == 0) g_Cfg.ym9BitDac = !g_Cfg.ym9BitDac;
            else if (idx == 1) g_Cfg.ladderDistort = !g_Cfg.ladderDistort;
            else if (idx == 2) g_Cfg.halfClock26k = !g_Cfg.halfClock26k;
            else if (idx == 3) g_Cfg.consoleFilter = (g_Cfg.consoleFilter + 1) % 3;
        } else if (y >= 134 && y <= 160) {
            int idx = (x - 12) / 77;
            if (idx >= 0 && idx < 6) { g_Cfg.bufferSize = sizes[idx]; g_Cfg.pendingReset = true; }
        }
        InvalidateRect(hWnd, NULL, FALSE); return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) { PAINTSTRUCT ps; HDC hdc = BeginPaint(hWnd, &ps); PaintConsole(hWnd, hdc); EndPaint(hWnd, &ps); return 0; }
    if (msg == WM_CLOSE) { KillTimer(hWnd, 1); DestroyWindow(hWnd); g_hCtlWnd = NULL; return 0; }
    return DefWindowProcA(hWnd, msg, wp, lp);
}

void OpenAsioConsole() {
    if (g_hCtlWnd && IsWindow(g_hCtlWnd)) { SetWindowPos(g_hCtlWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); return; }
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = ConsoleWndProc; wc.hInstance = GetModuleHandleA(NULL); wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.lpszClassName = "SegaYm2612AsioCtl"; RegisterClassA(&wc);
    g_hCtlWnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_NOACTIVATE, "SegaYm2612AsioCtl", "Sega Genesis YM2612 ASIO Control Panel", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, 200, 160, 492, 236, NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (g_hCtlWnd) SetTimer(g_hCtlWnd, 1, 50, NULL);
}

CFactoryTemplate g_Templates[1] = { { L"Sega Genesis YM2612 ASIO", &CLSID_SegaYm2612Asio, SegaYm2612Asio::CreateInstance } };
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);

extern "C" HRESULT __stdcall DllRegisterServer() {
    MEMORY_BASIC_INFORMATION mbi; VirtualQuery((void*)&DllRegisterServer, &mbi, sizeof(mbi));
    char path[MAX_PATH]; GetModuleFileNameA((HMODULE)mbi.AllocationBase, path, MAX_PATH);
    HKEY k = NULL;
    if (RegCreateKeyExA(HKEY_CLASSES_ROOT, "CLSID\\" SEGA_CLSID_STR, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExA(k, NULL, 0, REG_SZ, (BYTE*)SEGA_NAME, (DWORD)strlen(SEGA_NAME) + 1); HKEY in = NULL;
        if (RegCreateKeyExA(k, "InprocServer32", 0, NULL, 0, KEY_WRITE, NULL, &in, NULL) == ERROR_SUCCESS) {
            RegSetValueExA(in, NULL, 0, REG_SZ, (BYTE*)path, (DWORD)strlen(path) + 1); RegSetValueExA(in, "ThreadingModel", 0, REG_SZ, (BYTE*)"Apartment", 10); RegCloseKey(in);
        }
        RegCloseKey(k);
    }
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\" SEGA_NAME, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExA(k, "CLSID", 0, REG_SZ, (BYTE*)SEGA_CLSID_STR, (DWORD)strlen(SEGA_CLSID_STR) + 1);
        RegSetValueExA(k, "Description", 0, REG_SZ, (BYTE*)SEGA_NAME, (DWORD)strlen(SEGA_NAME) + 1); RegCloseKey(k);
    }
    return S_OK;
}
extern "C" HRESULT __stdcall DllUnregisterServer() {
    RegDeleteKeyA(HKEY_CLASSES_ROOT, "CLSID\\" SEGA_CLSID_STR "\\InprocServer32");
    RegDeleteKeyA(HKEY_CLASSES_ROOT, "CLSID\\" SEGA_CLSID_STR);
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\" SEGA_NAME);
    return S_OK;
}
class AsioSample { public: void bufferSwitch(); };
void AsioSample::bufferSwitch() {}
