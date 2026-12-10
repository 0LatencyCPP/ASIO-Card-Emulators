// asiosmpl.h - Part 1 of 2 (Overall Part 1 of 4)
// Commodore Amiga 500/1200 Paula (MOS 8364) 8-Bit ASIO 2.3 Driver

#ifndef _asiosmpl_
#define _asiosmpl_

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>

#include "asiosys.h"
#include "rpc.h"
#include "rpcndr.h"
#include <unknwn.h>
#include "iasiodrv.h"
#include "combase.h"

#pragma comment(lib, "winmm.lib")

// Preserve Steinberg's exact CLSID & class name so dllentry.cpp / register.cpp link cleanly
// {188135E1-D565-11d2-854F-00A0C99F5D19}
extern CLSID CLSID_ASIO_DRIVER;

enum {
    kBlockFrames   = 512,
    kNumChannels   = 2,
    kWaveRingCount = 4
};

struct AmigaDspState {
    int   waveOutDeviceId; // 0 = Default Windows Mapper, 1..N = Specific Soundcard
    int   bufferFrames;    // 256, 512, 1024
    int   paulaRateMode;   // 0 = 28.8 kHz (PAL Max), 1 = 22.05 kHz (ProTracker), 2 = 16.5 kHz (Lo-Fi)
    bool  eightBitDac;     // true = Authentic 8-bit Paula DAC, false = Clean 24-bit Bypass
    bool  ledFilterOn;     // true = Amiga 4.5 kHz Power-LED Lowpass Filter engaged
    bool  a500FixedFilter; // true = Amiga 7.0 kHz static reconstruction filter
    float stereoBlend;     // 0.0 = Classic Wide Amiga LRRL Hard-Pan, 0.35 = Headphone Crossfeed
    float outputGain;      // 0.0 .. 1.25

    // Internal Paula DSP state
    double holdAccum;
    float  holdL, holdR;
    float  lp1L, lp2L, lp1R, lp2R;
    float  led1L, led2L, led1R, led2R;
    float  peakL, peakR;
    char   statusText[128];
};

class AsioSample : public IASIO, public CUnknown {
public:
    AsioSample(LPUNKNOWN pUnk, HRESULT *phr);
    ~AsioSample();

    DECLARE_IUNKNOWN
    static CUnknown *CreateInstance(LPUNKNOWN pUnk, HRESULT *phr);
    virtual HRESULT STDMETHODCALLTYPE NonDelegatingQueryInterface(REFIID riid, void **ppv);

    // IASIO Standard Methods
    ASIOBool init(void *sysRef);
    void getDriverName(char *name);
    long getDriverVersion();
    void getErrorMessage(char *string);
    ASIOError start();
    ASIOError stop();
    ASIOError getChannels(long *numInputChannels, long *numOutputChannels);
    ASIOError getLatencies(long *inputLatency, long *outputLatency);
    ASIOError getBufferSize(long *minSize, long *maxSize, long *preferredSize, long *granularity);
    ASIOError canSampleRate(ASIOSampleRate sampleRate);
    ASIOError getSampleRate(ASIOSampleRate *sampleRate);
    ASIOError setSampleRate(ASIOSampleRate sampleRate);
    ASIOError getClockSources(ASIOClockSource *clocks, long *numSources);
    ASIOError setClockSource(long index);
    ASIOError getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp);
    ASIOError getChannelInfo(ASIOChannelInfo *info);
    ASIOError createBuffers(ASIOBufferInfo *bufferInfos, long numChannels, long bufferSize, ASIOCallbacks *callbacks);
    ASIOError disposeBuffers();
    ASIOError controlPanel();
    ASIOError future(long selector, void *opt);
    ASIOError outputReady();

    void bufferSwitch();
    long   GetBlockFrames() const { return blockFrames; }
    double GetSampleRate() const  { return sampleRate; }
	void OpenAmigaControlPanel(HWND parent);
    void CloseAmigaControlPanel();
    void RestartAudioHardware();
    void timerOn();
    void timerOff();
    long getMilliSeconds() { return 0; }

    AmigaDspState amiga;

private:
    bool OpenWaveOut();
    void CloseWaveOut();

    double         sampleRate;
    ASIOCallbacks *callbacks;
    ASIOBufferInfo bufferInfos[kNumChannels * 2];
    long           activeChannels;
    long           blockFrames;
    bool           started;
    bool           timeInfoMode;
    bool           tcRead;
    ASIOTime       asioTime;
    double         samplePosition;
    double         nanoSeconds;

    // Double-buffered ASIO host buffers (Int32LSB)
    long          *inBuf[kNumChannels][2];
    long          *outBuf[kNumChannels][2];
    long           toggle;

    // Physical Windows WaveOut Hardware Ring
    HWAVEOUT       hWaveOut;
    WAVEHDR        waveHdrs[kWaveRingCount];
    short         *wavePcm[kWaveRingCount];
    int            waveWriteIdx;
    HWND           hwndPanel;
    char           errorMessage[128];
};
// asiosmpl.h - Part 2 of 2 (Overall Part 2 of 4)
// Commodore Amiga Paula (MOS 8364) 8-Bit DAC + Analog LED Filter & Amiga Control Panel GDI

inline RECT AmigaRect(int l, int t, int r, int b) {
    RECT rc = { l, t, r, b };
    return rc;
}

// ============================================================================
// COMMODORE AMIGA 500/1200 PAULA (MOS 8364) 8-BIT DAC & ANALOG FILTER ENGINE
// ============================================================================
inline void ProcessAmigaPaulaBuffer(AmigaDspState* st, const long* hostL, const long* hostR,
                                    short* outInterleaved, int frames, double hostSr) {
    if (hostSr < 8000.0) hostSr = 44100.0;

    // Select Amiga Paula DMA sample rate
    double paulaSr = (st->paulaRateMode == 0) ? 28867.0 : (st->paulaRateMode == 1 ? 22050.0 : 16500.0);
    double stepRatio = paulaSr / hostSr;
    if (stepRatio > 1.0) stepRatio = 1.0;

    // Analog Lowpass Filter coefficients (clamped <= 0.85 for rock-solid stability)
    float fFixed = 2.0f * sinf(3.1415926f * 7000.0f / (float)hostSr);
    if (fFixed > 0.82f) fFixed = 0.82f;
    float fLed   = 2.0f * sinf(3.1415926f * 4400.0f / (float)hostSr);
    if (fLed > 0.65f) fLed = 0.65f;

    float maxL = 0.0f, maxR = 0.0f;

    for (int i = 0; i < frames; ++i) {
        // Convert ASIO 32-bit signed integer (-2147483648..2147483647) to float (-1.0..+1.0)
        float inL = hostL ? ((float)hostL[i] / 2147483648.0f) : 0.0f;
        float inR = hostR ? ((float)hostR[i] / 2147483648.0f) : 0.0f;

        float sL = inL, sR = inR;

        if (st->eightBitDac) {
            // 1. Paula DMA Sample-and-Hold Decimation
            st->holdAccum += stepRatio;
            if (st->holdAccum >= 1.0) {
                st->holdAccum -= 1.0;
                // 2. 8-Bit Non-Linear Paula Quantization (256 discrete levels)
                float qL = floorf(inL * 127.0f + 0.5f) / 127.0f;
                float qR = floorf(inR * 127.0f + 0.5f) / 127.0f;
                if (qL > 1.0f) qL = 1.0f; if (qL < -1.0f) qL = -1.0f;
                if (qR > 1.0f) qR = 1.0f; if (qR < -1.0f) qR = -1.0f;
                st->holdL = qL;
                st->holdR = qR;
            }
            sL = st->holdL;
            sR = st->holdR;
        }

        // 3. Amiga 500 Static 7 kHz Analog Reconstruction Filter
        if (st->a500FixedFilter) {
            st->lp1L += fFixed * (sL - st->lp1L);
            st->lp2L += fFixed * (st->lp1L - st->lp2L);
            st->lp1R += fFixed * (sR - st->lp1R);
            st->lp2R += fFixed * (st->lp1R - st->lp2R);
            sL = st->lp2L;
            sR = st->lp2R;
        }

        // 4. Amiga 4.5 kHz Power-LED Lowpass Filter (dims power LED on A500/A1200)
        if (st->ledFilterOn) {
            st->led1L += fLed * (sL - st->led1L);
            st->led2L += fLed * (st->led1L - st->led2L);
            st->led1R += fLed * (sR - st->led1R);
            st->led2R += fLed * (st->led1R - st->led2R);
            sL = st->led2L;
            sR = st->led2R;
        }

        // 5. Amiga LRRL Stereo Crossfeed (0% = iconic hard-panned Amiga separation)
        float mixL = sL * (1.0f - st->stereoBlend * 0.5f) + sR * (st->stereoBlend * 0.5f);
        float mixR = sR * (1.0f - st->stereoBlend * 0.5f) + sL * (st->stereoBlend * 0.5f);

        mixL = tanhf(mixL * st->outputGain);
        mixR = tanhf(mixR * st->outputGain);

        if (fabsf(mixL) > maxL) maxL = fabsf(mixL);
        if (fabsf(mixR) > maxR) maxR = fabsf(mixR);

        outInterleaved[i * 2]     = (short)(mixL * 32760.0f);
        outInterleaved[i * 2 + 1] = (short)(mixR * 32760.0f);
    }

    st->peakL = maxL;
    st->peakR = maxR;
}

// ============================================================================
// 1985 COMMODORE AMIGA 500 / WORKBENCH RETRO BEVEL & POWER LED GDI CONTROLS
// ============================================================================
inline void DrawAmigaBevel(HDC hdc, RECT r, COLORREF bg, bool sunken) {
    HBRUSH hBr = CreateSolidBrush(bg);
    FillRect(hdc, &r, hBr);
    DeleteObject(hBr);

    HPEN hHi = CreatePen(PS_SOLID, 2, sunken ? RGB(45, 48, 54) : RGB(250, 248, 240));
    HPEN hLo = CreatePen(PS_SOLID, 2, sunken ? RGB(250, 248, 240) : RGB(45, 48, 54));
    HPEN oPn = (HPEN)SelectObject(hdc, hHi);
    MoveToEx(hdc, r.left, r.bottom - 1, NULL);
    LineTo(hdc, r.left, r.top);
    LineTo(hdc, r.right - 1, r.top);
    SelectObject(hdc, hLo);
    LineTo(hdc, r.right - 1, r.bottom - 1);
    LineTo(hdc, r.left, r.bottom - 1);
    SelectObject(hdc, oPn);
    DeleteObject(hHi);
    DeleteObject(hLo);
}

inline void DrawAmigaLedIndicator(HDC hdc, RECT r, const char* label, bool ledBright, COLORREF brightCol, COLORREF dimCol) {
    DrawAmigaBevel(hdc, r, RGB(54, 58, 66), true);
    RECT bulb = AmigaRect(r.left + 10, r.top + 9, r.left + 32, r.bottom - 9);
    HBRUSH hBulb = CreateSolidBrush(ledBright ? brightCol : dimCol);
    FillRect(hdc, &bulb, hBulb);
    DeleteObject(hBulb);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, ledBright ? RGB(255, 255, 255) : RGB(150, 158, 168));
    RECT tr = AmigaRect(r.left + 40, r.top + 2, r.right - 6, r.bottom - 2);
    DrawTextA(hdc, label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

#endif // _asiosmpl_
