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

// {E8C5A4D7-9F56-4B3C-8D75-9C28E6A354E1}
static const GUID CLSID_SnesSpcAsio = { 0xe8c5a4d7, 0x9f56, 0x4b3c, { 0x8d, 0x75, 0x9c, 0x28, 0xe6, 0xa3, 0x54, 0xe1 } };
#define SNES_NAME      "SNES SPC700 16-Bit ASIO"
#define SNES_CLSID_STR "{E8C5A4D7-9F56-4B3C-8D75-9C28E6A354E1}"

struct SnesCfg {
    long   bufferSize;
    double sampleRate;
    bool   lockRate;
    bool   pendingReset;
    bool   snes32kGaussian; // 32.0 kHz S-DSP Gaussian interpolation
    bool   brr4BitMode;     // 4-bit BRR ADPCM block grit
    int    echoMode;        // 0=OFF, 1=DKC Cave (160ms), 2=Chrono Hall (280ms)
    bool   analogLpFilter;  // 1991 SNES RCA output low-pass warmth
    float  peakL;
    float  peakR;
};

SnesCfg g_Cfg = { 256, 44100.0, false, false, true, true, 1, true, 0.0f, 0.0f };
class SnesSpcAsio;
SnesSpcAsio* g_pDrv = NULL;
void OpenAsioConsole();

// Sony S-DSP 32kHz 4-Point Gaussian + 4-Bit BRR + 8-Tap Echo Engine
struct SnesDspEngine {
    double phase;
    float  hL[4], hR[4];
    float  outPrevL, outPrevR, outCurL, outCurR;
    float  brrPrevL, brrPrevR;
    float  lpL, lpR;
    float  echoBufL[16384], echoBufR[16384];
    int    echoIdx;
    float  echoLpL, echoLpR;

    void reset() {
        phase = 0.0;
        for (int i = 0; i < 4; ++i) hL[i] = hR[i] = 0.0f;
        outPrevL = outPrevR = outCurL = outCurR = brrPrevL = brrPrevR = lpL = lpR = echoLpL = echoLpR = 0.0f;
        echoIdx = 0;
        memset(echoBufL, 0, sizeof(echoBufL));
        memset(echoBufR, 0, sizeof(echoBufR));
    }

    float brrQuantize(float x, float& prev) {
        // Simulates SNES 4-bit BRR ADPCM differential step + gentle console saturation
        float diff = x - prev;
        float step = 1.0f / 14.0f;
        float qDiff = floorf(diff / step + 0.5f) * step;
        float y = prev * 0.96f + qDiff;
        if (y > 0.98f) y = 0.98f; if (y < -0.98f) y = -0.98f;
        prev = y;
        return y;
    }

    void process(long* inL, long* inR, short* pcm, long frames, double hostSr) {
        double step = 32000.0 / hostSr;
        if (step > 1.0) step = 1.0;
        float aOut = 1.0f - expf(-6.2831853f * 11500.0f / (float)hostSr);
        float aEcho = 1.0f - expf(-6.2831853f * 3200.0f / (float)hostSr);
        int echoDelay = (g_Cfg.echoMode == 1) ? (int)(hostSr * 0.16) : (int)(hostSr * 0.28);
        if (echoDelay > 16000) echoDelay = 16000;
        float echoMix = (g_Cfg.echoMode == 1) ? 0.22f : ((g_Cfg.echoMode == 2) ? 0.34f : 0.0f);
        float echoFb  = (g_Cfg.echoMode == 1) ? 0.38f : 0.52f;

        float pkL = 0.0f, pkR = 0.0f;
        for (long i = 0; i < frames; ++i) {
            float fl = inL ? ((float)inL[i] / 2147483648.0f) : 0.0f;
            float fr = inR ? ((float)inR[i] / 2147483648.0f) : 0.0f;

            if (g_Cfg.snes32kGaussian) {
                hL[0] = hL[1]; hL[1] = hL[2]; hL[2] = hL[3]; hL[3] = fl;
                hR[0] = hR[1]; hR[1] = hR[2]; hR[2] = hR[3]; hR[3] = fr;
                phase += step;
                if (phase >= 1.0) {
                    phase -= 1.0;
                    outPrevL = outCurL; outPrevR = outCurR;
                    // 4-point Gaussian kernel weights (0.12, 0.38, 0.38, 0.12)
                    float gL = 0.12f * hL[0] + 0.38f * hL[1] + 0.38f * hL[2] + 0.12f * hL[3];
                    float gR = 0.12f * hR[0] + 0.38f * hR[1] + 0.38f * hR[2] + 0.12f * hR[3];
                    if (g_Cfg.brr4BitMode) {
                        gL = brrQuantize(gL, brrPrevL);
                        gR = brrQuantize(gR, brrPrevR);
                    }
                    outCurL = gL; outCurR = gR;
                }
                float t = (float)phase;
                fl = outPrevL + (outCurL - outPrevL) * t;
                fr = outPrevR + (outCurR - outPrevR) * t;
            } else if (g_Cfg.brr4BitMode) {
                fl = brrQuantize(fl, brrPrevL);
                fr = brrQuantize(fr, brrPrevR);
            }

            // SNES 8-Tap FIR Filtered Echo Buffer
            if (g_Cfg.echoMode > 0) {
                int rd = (echoIdx - echoDelay + 16384) & 16383;
                float eL = echoBufL[rd], eR = echoBufR[rd];
                echoLpL += aEcho * (eL - echoLpL);
                echoLpR += aEcho * (eR - echoLpR);
                echoBufL[echoIdx] = fl + echoLpL * echoFb;
                echoBufR[echoIdx] = fr + echoLpR * echoFb;
                echoIdx = (echoIdx + 1) & 16383;
                fl += echoLpL * echoMix;
                fr += echoLpR * echoMix;
            }

            // 1991 SNES RCA Output Analog Low-Pass Warmth
            if (g_Cfg.analogLpFilter) {
                lpL += aOut * (fl - lpL);
                lpR += aOut * (fr - lpR);
                fl = lpL; fr = lpR;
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
class SnesSpcAsio : public IASIO, public CUnknown {
public:
    SnesSpcAsio(LPUNKNOWN pUnk, HRESULT* phr)
        : CUnknown(TEXT(SNES_NAME), pUnk, phr), running_(false), hThread_(NULL), ready_(false), bufIdx_(0), pos_(0) {
        memset(&cb_, 0, sizeof(cb_));
        for (int i = 0; i < 2; ++i) out_[i][0] = out_[i][1] = in_[i][0] = in_[i][1] = NULL;
        dsp_.reset();
        g_pDrv = this;
        if (phr) *phr = S_OK;
    }
    virtual ~SnesSpcAsio() { stop(); disposeBuffers(); }

    ASIOCallbacks cb_;
    DECLARE_IUNKNOWN
    STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void** ppv) {
        if (IsEqualIID(riid, CLSID_SnesSpcAsio)) return GetInterface(static_cast<IASIO*>(this), ppv);
        return CUnknown::NonDelegatingQueryInterface(riid, ppv);
    }

    static CUnknown* CreateInstance(LPUNKNOWN pUnk, HRESULT* phr) { return new SnesSpcAsio(pUnk, phr); }

    virtual ASIOBool init(void*) { timeBeginPeriod(1); return ASIOTrue; }
    virtual void getDriverName(char* n) { strcpy(n, SNES_NAME); }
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
        c[0].isCurrentSource = ASIOTrue; strcpy(c[0].name, "Sony SPC700 24.576MHz Clock"); *n = 1; return ASE_OK;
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
        sprintf(info->name, info->isInput ? "SNES In %d" : (info->channel == 0 ? "S-DSP Out L" : "S-DSP Out R"), info->channel + 1);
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
    static DWORD WINAPI ThreadProc(LPVOID p) { ((SnesSpcAsio*)p)->Run(); return 0; }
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
    SnesDspEngine dsp_;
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

    // 1991 North American Super Nintendo Two-Tone Gray + Royal Purple Chassis
    CtlFill(mem, 0, 0, w, h, RGB(196, 194, 204)); CtlBox(mem, 0, 0, w, h, RGB(92, 68, 158));
    CtlFill(mem, 12, 10, w - 24, 34, RGB(78, 54, 148));
    SelectObject(mem, fB); SetTextColor(mem, RGB(245, 242, 255));
    TextOutA(mem, 20, 19, "SUPER NINTENDO // SONY SPC700 + S-DSP ASIO DRIVER", 49);
    CtlFill(mem, w - 34, 21, 12, 12, RGB(235, 45, 45)); // Classic Red SNES Power LED

    SelectObject(mem, fS);
    const char* echoNames[3] = { "S-DSP Echo: OFF", "Echo: DKC Cave (160ms)", "Echo: Chrono Hall (280ms)" };
    const char* btns[4] = {
        g_Cfg.snes32kGaussian ? "32kHz Gaussian: ON" : "32kHz Gaussian: OFF",
        g_Cfg.brr4BitMode ? "BRR 4-Bit ADPCM: ON" : "BRR 4-Bit ADPCM: OFF",
        echoNames[g_Cfg.echoMode % 3],
        g_Cfg.analogLpFilter ? "1991 RCA Filter: ON" : "1991 RCA Filter: OFF"
    };
    bool lit[4] = { g_Cfg.snes32kGaussian, g_Cfg.brr4BitMode, g_Cfg.echoMode > 0, g_Cfg.analogLpFilter };
    for (int i = 0; i < 4; ++i) {
        int bx = 12 + (i % 2) * 234, by = 54 + (i / 2) * 38;
        CtlFill(mem, bx, by, 226, 30, lit[i] ? RGB(108, 82, 178) : RGB(154, 150, 166));
        CtlBox(mem, bx, by, 226, 30, RGB(64, 46, 122));
        SetTextColor(mem, lit[i] ? RGB(255, 255, 255) : RGB(28, 26, 36));
        TextOutA(mem, bx + 14, by + 9, btns[i], (int)strlen(btns[i]));
    }

    const long sizes[6] = { 64, 128, 256, 512, 1024, 2048 };
    for (int i = 0; i < 6; ++i) {
        int bx = 12 + i * 77; bool sel = (g_Cfg.bufferSize == sizes[i]);
        CtlFill(mem, bx, 134, 71, 26, sel ? RGB(144, 122, 204) : RGB(164, 160, 174));
        CtlBox(mem, bx, 134, 71, 26, RGB(78, 54, 148));
        SetTextColor(mem, sel ? RGB(255, 255, 255) : RGB(32, 30, 40));
        char bs[16]; sprintf(bs, "%ld smp", sizes[i]); TextOutA(mem, bx + 12, 140, bs, (int)strlen(bs));
    }

    CtlFill(mem, 12, 170, 462, 10, RGB(44, 40, 56)); CtlFill(mem, 12, 184, 462, 10, RGB(44, 40, 56));
    int mL = (int)(g_Cfg.peakL * 462.0f); if (mL > 462) mL = 462;
    int mR = (int)(g_Cfg.peakR * 462.0f); if (mR > 462) mR = 462;
    CtlFill(mem, 12, 170, mL, 10, RGB(148, 118, 235));
    CtlFill(mem, 12, 184, mR, 10, RGB(148, 118, 235));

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
            if (idx == 0) g_Cfg.snes32kGaussian = !g_Cfg.snes32kGaussian;
            else if (idx == 1) g_Cfg.brr4BitMode = !g_Cfg.brr4BitMode;
            else if (idx == 2) g_Cfg.echoMode = (g_Cfg.echoMode + 1) % 3;
            else if (idx == 3) g_Cfg.analogLpFilter = !g_Cfg.analogLpFilter;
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
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = ConsoleWndProc; wc.hInstance = GetModuleHandleA(NULL); wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.lpszClassName = "SnesSpcAsioCtl"; RegisterClassA(&wc);
    g_hCtlWnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_NOACTIVATE, "SnesSpcAsioCtl", "Super Nintendo SPC700 ASIO Control Panel", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, 190, 150, 492, 236, NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (g_hCtlWnd) SetTimer(g_hCtlWnd, 1, 50, NULL);
}

CFactoryTemplate g_Templates[1] = { { L"SNES SPC700 16-Bit ASIO", &CLSID_SnesSpcAsio, SnesSpcAsio::CreateInstance } };
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);

extern "C" HRESULT __stdcall DllRegisterServer() {
    MEMORY_BASIC_INFORMATION mbi; VirtualQuery((void*)&DllRegisterServer, &mbi, sizeof(mbi));
    char path[MAX_PATH]; GetModuleFileNameA((HMODULE)mbi.AllocationBase, path, MAX_PATH);
    HKEY k = NULL;
    if (RegCreateKeyExA(HKEY_CLASSES_ROOT, "CLSID\\" SNES_CLSID_STR, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExA(k, NULL, 0, REG_SZ, (BYTE*)SNES_NAME, (DWORD)strlen(SNES_NAME) + 1); HKEY in = NULL;
        if (RegCreateKeyExA(k, "InprocServer32", 0, NULL, 0, KEY_WRITE, NULL, &in, NULL) == ERROR_SUCCESS) {
            RegSetValueExA(in, NULL, 0, REG_SZ, (BYTE*)path, (DWORD)strlen(path) + 1); RegSetValueExA(in, "ThreadingModel", 0, REG_SZ, (BYTE*)"Apartment", 10); RegCloseKey(in);
        }
        RegCloseKey(k);
    }
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\" SNES_NAME, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExA(k, "CLSID", 0, REG_SZ, (BYTE*)SNES_CLSID_STR, (DWORD)strlen(SNES_CLSID_STR) + 1);
        RegSetValueExA(k, "Description", 0, REG_SZ, (BYTE*)SNES_NAME, (DWORD)strlen(SNES_NAME) + 1); RegCloseKey(k);
    }
    return S_OK;
}
extern "C" HRESULT __stdcall DllUnregisterServer() {
    RegDeleteKeyA(HKEY_CLASSES_ROOT, "CLSID\\" SNES_CLSID_STR "\\InprocServer32");
    RegDeleteKeyA(HKEY_CLASSES_ROOT, "CLSID\\" SNES_CLSID_STR);
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\" SNES_NAME);
    return S_OK;
}
class AsioSample { public: void bufferSwitch(); };
void AsioSample::bufferSwitch() {}
