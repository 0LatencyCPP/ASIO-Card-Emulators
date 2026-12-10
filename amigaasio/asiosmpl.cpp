// asiosmpl.cpp - Part 1 of 2
// Commodore Amiga Paula (MOS 8364) 8-Bit ASIO 2.3 Driver (DirectSound Continuous Ring Engine)

#define private public
#include "asiosmpl.h"
#undef private
#include <dsound.h>
#include <math.h>
#pragma comment(lib, "dsound.lib")

// {188135E1-D565-11d2-854F-00A0C99F5D19}
CLSID CLSID_ASIO_DRIVER = { 0x188135e1, 0xd565, 0x11d2, { 0x85, 0x4f, 0x00, 0xa0, 0xc9, 0x9f, 0x5d, 0x19 } };

static HANDLE g_asioThread = NULL;
static volatile bool g_threadRun = false;
static volatile bool g_pendingReset = false;
static AsioSample* g_activeAsio = NULL;

// Continuous Paula Sample-and-Hold + Analog Filter State (Zero Buffer-Seam Clicks)
struct PaulaSmoothState {
    double holdPhase;
    float  heldL, heldR;
    float  lp7L, lp7R;     // A500 fixed 7.0 kHz reconstruction filter
    float  lpLedL, lpLedR; // Power-LED 4.5 kHz filter
    void reset() { holdPhase = 0.0; heldL = heldR = lp7L = lp7R = lpLedL = lpLedR = 0.0f; }
};
static PaulaSmoothState g_paulaDsp = { 0 };

static void RenderAmigaClean(AmigaDspState* st, long* inL, long* inR, short* outPcm, long frames, double hostSr) {
    const double paulaRates[3] = { 28867.0, 22050.0, 16574.0 };
    double targetSr = paulaRates[st->paulaRateMode % 3];
    double step = targetSr / hostSr;
    if (step > 1.0) step = 1.0;

    float a7   = 1.0f - expf(-6.2831853f * 7000.0f / (float)hostSr);
    float aLed = 1.0f - expf(-6.2831853f * 4500.0f / (float)hostSr);
    float pkL = 0.0f, pkR = 0.0f;

    for (long i = 0; i < frames; ++i) {
        float fl = inL ? ((float)inL[i] / 2147483648.0f) : 0.0f;
        float fr = inR ? ((float)inR[i] / 2147483648.0f) : 0.0f;

        // Amiga LRRL hardware stereo crossfeed
        float mixL = fl * (1.0f - st->stereoBlend * 0.5f) + fr * (st->stereoBlend * 0.5f);
        float mixR = fr * (1.0f - st->stereoBlend * 0.5f) + fl * (st->stereoBlend * 0.5f);

        if (st->eightBitDac) {
            // Paula DMA Sample-and-Hold Clock
            g_paulaDsp.holdPhase += step;
            if (g_paulaDsp.holdPhase >= 1.0) {
                g_paulaDsp.holdPhase -= 1.0;
                // Authentic 8-Bit Signed Quantization (-128..+127)
                float qL = floorf(mixL * 127.0f + 0.5f) / 127.0f;
                float qR = floorf(mixR * 127.0f + 0.5f) / 127.0f;
                if (qL > 1.0f) qL = 1.0f; if (qL < -1.0f) qL = -1.0f;
                if (qR > 1.0f) qR = 1.0f; if (qR < -1.0f) qR = -1.0f;
                g_paulaDsp.heldL = qL;
                g_paulaDsp.heldR = qR;
            }
            mixL = g_paulaDsp.heldL;
            mixR = g_paulaDsp.heldR;
        }

        // Amiga 500 Fixed 7.0 kHz Reconstruction Filter
        if (st->a500FixedFilter) {
            g_paulaDsp.lp7L += a7 * (mixL - g_paulaDsp.lp7L);
            g_paulaDsp.lp7R += a7 * (mixR - g_paulaDsp.lp7R);
            mixL = g_paulaDsp.lp7L;
            mixR = g_paulaDsp.lp7R;
        }

        // Power-LED 4.5 kHz Low-Pass Filter
        if (st->ledFilterOn) {
            g_paulaDsp.lpLedL += aLed * (mixL - g_paulaDsp.lpLedL);
            g_paulaDsp.lpLedR += aLed * (mixR - g_paulaDsp.lpLedR);
            mixL = g_paulaDsp.lpLedL;
            mixR = g_paulaDsp.lpLedR;
        }

        mixL *= st->outputGain;
        mixR *= st->outputGain;
        if (fabsf(mixL) > pkL) pkL = fabsf(mixL);
        if (fabsf(mixR) > pkR) pkR = fabsf(mixR);
        if (mixL > 1.0f) mixL = 1.0f; if (mixL < -1.0f) mixL = -1.0f;
        if (mixR > 1.0f) mixR = 1.0f; if (mixR < -1.0f) mixR = -1.0f;

        outPcm[i * 2]     = (short)(mixL * 32767.0f);
        outPcm[i * 2 + 1] = (short)(mixR * 32767.0f);
    }
    st->peakL = pkL * 0.5f + st->peakL * 0.5f;
    st->peakR = pkR * 0.5f + st->peakR * 0.5f;
}

static DWORD WINAPI AmigaAsioThreadProc(LPVOID lpParam) {
    AsioSample* drv = g_activeAsio;
    if (!drv) return 0;

    long bs = drv->GetBlockFrames();
    double sr = drv->GetSampleRate();
    DWORD blockBytes = (DWORD)(bs * 4);
    DWORD dsBytes = (DWORD)(sr * 4);
    if (dsBytes < blockBytes * 4) dsBytes = blockBytes * 4;

    LPDIRECTSOUND8 pDS = NULL;
    LPDIRECTSOUNDBUFFER pDSB = NULL;
    if (DirectSoundCreate8(NULL, &pDS, NULL) == DS_OK && pDS) {
        pDS->SetCooperativeLevel(GetDesktopWindow(), DSSCL_PRIORITY);
        WAVEFORMATEX wfx = { WAVE_FORMAT_PCM, 2, (DWORD)sr, (DWORD)sr * 4, 4, 16, 0 };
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

    short pcm[8192];
    DWORD wrPos = 0;
    bool startedWrite = false;

    while (g_threadRun && g_activeAsio) {
        long curIdx = drv->toggle;
        drv->bufferSwitch();

        if (g_pendingReset) {
            g_pendingReset = false;
            if (drv->callbacks && drv->callbacks->asioMessage)
                drv->callbacks->asioMessage(kAsioResetRequest, 0, NULL, NULL);
            break;
        }

        RenderAmigaClean(&drv->amiga, drv->outBuf[0][curIdx], drv->outBuf[1][curIdx], pcm, bs, sr);

        if (pDSB) {
            DWORD pPos = 0, sWr = 0;
            pDSB->GetCurrentPosition(&pPos, &sWr);
            DWORD leadBytes = (DWORD)(sr * 4 / 30);
            if (leadBytes < blockBytes * 3) leadBytes = blockBytes * 3;
            if (!startedWrite) { wrPos = (pPos + leadBytes) % dsBytes; startedWrite = true; }
            DWORD dist = (wrPos >= pPos) ? (wrPos - pPos) : (dsBytes - pPos + wrPos);
            if (dist < blockBytes * 2) wrPos = (pPos + leadBytes) % dsBytes;

            void *p1 = NULL, *p2 = NULL; DWORD b1 = 0, b2 = 0;
            if (pDSB->Lock(wrPos, blockBytes, &p1, &b1, &p2, &b2, 0) == DS_OK) {
                memcpy(p1, pcm, b1);
                if (p2 && b2 > 0) memcpy(p2, ((char*)pcm) + b1, b2);
                pDSB->Unlock(p1, b1, p2, b2);
                wrPos = (wrPos + blockBytes) % dsBytes;
            }
            while (g_threadRun) {
                pDSB->GetCurrentPosition(&pPos, &sWr);
                DWORD ahead = (wrPos >= pPos) ? (wrPos - pPos) : (dsBytes - pPos + wrPos);
                if (ahead <= leadBytes || ahead > dsBytes / 2) break;
                Sleep(1);
            }
        }
    }

    if (pDSB) { pDSB->Stop(); pDSB->Release(); }
    if (pDS) pDS->Release();
    return 0;
}
// asiosmpl.cpp - Part 2 of 2
// IASIO Interface, Thread-Safe Reset, No-Focus Amiga 500 Control Panel & COM Registration

CUnknown* AsioSample::CreateInstance(LPUNKNOWN pUnk, HRESULT *phr) {
    return (CUnknown*)new AsioSample(pUnk, phr);
}

HRESULT STDMETHODCALLTYPE AsioSample::NonDelegatingQueryInterface(REFIID riid, void **ppv) {
    if (riid == CLSID_ASIO_DRIVER) return GetInterface((IASIO*)this, ppv);
    return CUnknown::NonDelegatingQueryInterface(riid, ppv);
}

AsioSample::AsioSample(LPUNKNOWN pUnk, HRESULT *phr)
: CUnknown("AmigaPaulaASIO", pUnk, phr), sampleRate(44100.0), callbacks(NULL),
  activeChannels(0), blockFrames(kBlockFrames), started(false), timeInfoMode(false),
  tcRead(false), samplePosition(0.0), nanoSeconds(0.0), toggle(0),
  hWaveOut(NULL), waveWriteIdx(0), hwndPanel(NULL) {
    ZeroMemory(bufferInfos, sizeof(bufferInfos));
    ZeroMemory(inBuf, sizeof(inBuf));
    ZeroMemory(outBuf, sizeof(outBuf));
    ZeroMemory(waveHdrs, sizeof(waveHdrs));
    ZeroMemory(wavePcm, sizeof(wavePcm));
    ZeroMemory(&asioTime, sizeof(asioTime));
    ZeroMemory(&amiga, sizeof(amiga));

    amiga.waveOutDeviceId = 0;
    amiga.bufferFrames    = 256;
    amiga.paulaRateMode   = 0;      // 28.8 kHz PAL Max
    amiga.eightBitDac     = true;   // Authentic 8-Bit Paula DAC ON
    amiga.ledFilterOn     = false;  // 4.5 kHz Power-LED filter toggle
    amiga.a500FixedFilter = true;   // 7.0 kHz Amiga 500 reconstruction filter
    amiga.stereoBlend     = 0.15f;
    amiga.outputGain      = 0.95f;
    g_paulaDsp.reset();
    strcpy(amiga.statusText, "Amiga Paula MOS 8364 Ready (8-Bit / 28.8 kHz)");
}

AsioSample::~AsioSample() {
    stop();
    disposeBuffers();
    CloseAmigaControlPanel();
}

ASIOBool AsioSample::init(void *sysRef) {
    g_activeAsio = this;
    return ASIOTrue;
}

void AsioSample::getDriverName(char *name) { strcpy(name, "Amiga Paula 8-Bit ASIO"); }
long AsioSample::getDriverVersion() { return 110; }
void AsioSample::getErrorMessage(char *string) { strcpy(string, errorMessage); }

ASIOError AsioSample::getChannels(long *numInputChannels, long *numOutputChannels) {
    *numInputChannels  = kNumChannels;
    *numOutputChannels = kNumChannels;
    return ASE_OK;
}

ASIOError AsioSample::getLatencies(long *inputLatency, long *outputLatency) {
    *inputLatency  = blockFrames;
    *outputLatency = blockFrames * 2;
    return ASE_OK;
}

ASIOError AsioSample::getBufferSize(long *minSize, long *maxSize, long *preferredSize, long *granularity) {
    *minSize       = 64;
    *maxSize       = 2048;
    *preferredSize = amiga.bufferFrames;
    *granularity   = 0;
    return ASE_OK;
}

ASIOError AsioSample::canSampleRate(ASIOSampleRate sr) {
    return (sr == 44100.0 || sr == 48000.0) ? ASE_OK : ASE_NoClock;
}

ASIOError AsioSample::getSampleRate(ASIOSampleRate *sr) { *sr = sampleRate; return ASE_OK; }

ASIOError AsioSample::setSampleRate(ASIOSampleRate sr) {
    if (canSampleRate(sr) != ASE_OK) return ASE_NoClock;
    if (sampleRate != sr) {
        sampleRate = sr;
        g_pendingReset = true;
    }
    return ASE_OK;
}

ASIOError AsioSample::getClockSources(ASIOClockSource *clocks, long *numSources) {
    clocks[0].index = 0; clocks[0].associatedChannel = -1; clocks[0].associatedGroup = -1;
    clocks[0].isCurrentSource = ASIOTrue; strcpy(clocks[0].name, "Amiga Paula Master Clock");
    *numSources = 1;
    return ASE_OK;
}

ASIOError AsioSample::setClockSource(long index) { return (index == 0) ? ASE_OK : ASE_NotPresent; }

ASIOError AsioSample::getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp) {
    tStamp->lo = (unsigned long)fmod(nanoSeconds, 4294967296.0);
    tStamp->hi = (unsigned long)(nanoSeconds / 4294967296.0);
    sPos->lo   = (unsigned long)fmod(samplePosition, 4294967296.0);
    sPos->hi   = (unsigned long)(samplePosition / 4294967296.0);
    return ASE_OK;
}

ASIOError AsioSample::getChannelInfo(ASIOChannelInfo *info) {
    if (info->channel < 0 || info->channel >= kNumChannels) return ASE_InvalidParameter;
    info->type = ASIOSTInt32LSB;
    info->channelGroup = 0;
    info->isActive = ASIOFalse;
    for (long i = 0; i < activeChannels; ++i)
        if (bufferInfos[i].isInput == info->isInput && bufferInfos[i].channelNum == info->channel) info->isActive = ASIOTrue;
    sprintf(info->name, info->isInput ? "Paula In %d" : (info->channel == 0 ? "Amiga Left (Ch 1&4)" : "Amiga Right (Ch 2&3)"), info->channel + 1);
    return ASE_OK;
}

bool AsioSample::OpenWaveOut() { return true; }
void AsioSample::CloseWaveOut() {}

ASIOError AsioSample::createBuffers(ASIOBufferInfo *bInfos, long numChannels, long bufferSize, ASIOCallbacks *cb) {
    disposeBuffers();
    blockFrames    = (bufferSize >= 64 && bufferSize <= 2048) ? bufferSize : amiga.bufferFrames;
    amiga.bufferFrames = blockFrames;
    activeChannels = numChannels;
    callbacks      = cb;

    for (long i = 0; i < numChannels; ++i) {
        bufferInfos[i] = bInfos[i];
        long ch = bInfos[i].channelNum;
        if (ch < 0 || ch >= kNumChannels) continue;
        if (bInfos[i].isInput) {
            inBuf[ch][0] = (long*)calloc(blockFrames, sizeof(long));
            inBuf[ch][1] = (long*)calloc(blockFrames, sizeof(long));
            bInfos[i].buffers[0] = inBuf[ch][0];
            bInfos[i].buffers[1] = inBuf[ch][1];
        } else {
            outBuf[ch][0] = (long*)calloc(blockFrames, sizeof(long));
            outBuf[ch][1] = (long*)calloc(blockFrames, sizeof(long));
            bInfos[i].buffers[0] = outBuf[ch][0];
            bInfos[i].buffers[1] = outBuf[ch][1];
        }
    }
    return ASE_OK;
}

ASIOError AsioSample::disposeBuffers() {
    stop();
    for (int ch = 0; ch < kNumChannels; ++ch) {
        for (int b = 0; b < 2; ++b) {
            if (inBuf[ch][b])  { free(inBuf[ch][b]);  inBuf[ch][b]  = NULL; }
            if (outBuf[ch][b]) { free(outBuf[ch][b]); outBuf[ch][b] = NULL; }
        }
    }
    activeChannels = 0;
    return ASE_OK;
}

ASIOError AsioSample::start() {
    if (started) return ASE_OK;
    if (!callbacks) return ASE_NotPresent;
    g_paulaDsp.reset();
    samplePosition = 0.0;
    nanoSeconds    = 0.0;
    toggle         = 0;
    started        = true;
    g_activeAsio   = this;
    g_threadRun    = true;
    timeBeginPeriod(1);
    g_asioThread = CreateThread(NULL, 0, AmigaAsioThreadProc, NULL, 0, NULL);
    if (g_asioThread) SetThreadPriority(g_asioThread, THREAD_PRIORITY_TIME_CRITICAL);
    return ASE_OK;
}

ASIOError AsioSample::stop() {
    if (!started) return ASE_OK;
    started     = false;
    g_threadRun = false;
    if (g_asioThread) {
        WaitForSingleObject(g_asioThread, 500);
        CloseHandle(g_asioThread);
        g_asioThread = NULL;
    }
    timeEndPeriod(1);
    return ASE_OK;
}

void AsioSample::bufferSwitch() {
    if (!started || !callbacks || !callbacks->bufferSwitch) return;

    long curIdx = toggle;
    toggle ^= 1;

    samplePosition += blockFrames;
    nanoSeconds    += ((double)blockFrames / sampleRate) * 1000000000.0;

    if (callbacks->bufferSwitchTimeInfo) {
        asioTime.timeInfo.flags         = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
        asioTime.timeInfo.samplePosition.lo = (unsigned long)fmod(samplePosition, 4294967296.0);
        asioTime.timeInfo.samplePosition.hi = (unsigned long)(samplePosition / 4294967296.0);
        asioTime.timeInfo.systemTime.lo     = (unsigned long)fmod(nanoSeconds, 4294967296.0);
        asioTime.timeInfo.systemTime.hi     = (unsigned long)(nanoSeconds / 4294967296.0);
        asioTime.timeInfo.sampleRate        = sampleRate;
        callbacks->bufferSwitchTimeInfo(&asioTime, curIdx, ASIOTrue);
    } else {
        callbacks->bufferSwitch(curIdx, ASIOTrue);
    }
}

ASIOError AsioSample::future(long selector, void *opt) {
    if (selector == kAsioEnableTimeCodeRead)  { tcRead = true;  return ASE_OK; }
    if (selector == kAsioDisableTimeCodeRead) { tcRead = false; return ASE_OK; }
    if (selector == kAsioSetInputMonitor)     return ASE_OK;
    if (selector == kAsioCanTimeInfo)         { timeInfoMode = true; return ASE_OK; }
    if (selector == kAsioCanTimeCode)         return ASE_OK;
    return ASE_InvalidParameter;
}

ASIOError AsioSample::outputReady() { return ASE_OK; }

void AsioSample::RestartAudioHardware() {
    g_pendingReset = true;
}

static void RenderAmigaPanel(HDC hdc, AsioSample* drv, HFONT fb, HFONT fs) {
    AmigaDspState& st = drv->amiga;
    char buf[128];

    DrawAmigaBevel(hdc, AmigaRect(4, 4, 556, 396), RGB(214, 210, 196), false);
    HBRUSH hBar = CreateSolidBrush(RGB(0, 85, 170));
    RECT rBar = AmigaRect(10, 10, 550, 38);
    FillRect(hdc, &rBar, hBar);
    DeleteObject(hBar);

    SelectObject(hdc, fb); SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT rTitle = AmigaRect(18, 14, 540, 34);
    DrawTextA(hdc, "COMMODORE  AMIGA  PAULA (MOS 8364)  //  ASIO 2.3 DRIVER", -1, &rTitle, DT_LEFT | DT_SINGLELINE);

    DrawAmigaLedIndicator(hdc, AmigaRect(14, 48, 276, 82),
                          st.ledFilterOn ? "POWER LED: DIM (4.5kHz FILTER ON)" : "POWER LED: BRIGHT (FILTER OFF)",
                          !st.ledFilterOn, RGB(255, 55, 45), RGB(115, 28, 24));

    DrawAmigaLedIndicator(hdc, AmigaRect(284, 48, 546, 82),
                          st.eightBitDac ? "DAC: 8-BIT PAULA MOS 8364" : "DAC: 24-BIT CLEAN BYPASS",
                          st.eightBitDac, RGB(65, 235, 95), RGB(60, 68, 76));

    SelectObject(hdc, fs);
    const char* rateNames[3] = { "28.8 kHz (PAL Max DMA)", "22.05 kHz (ProTracker)", "16.5 kHz (Lo-Fi Demo)" };

    RECT bDev = AmigaRect(14, 94, 546, 132);
    DrawAmigaBevel(hdc, bDev, RGB(188, 184, 172), false);
    SetTextColor(hdc, RGB(20, 24, 30));
    sprintf(buf, "DirectSound Engine: Active @ %.1f kHz (Click to Reset)", drv->GetSampleRate() / 1000.0);
    DrawTextA(hdc, buf, -1, &bDev, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT bRate = AmigaRect(14, 142, 276, 182), bDac = AmigaRect(284, 142, 546, 182);
    DrawAmigaBevel(hdc, bRate, RGB(188, 184, 172), false);
    DrawAmigaBevel(hdc, bDac, st.eightBitDac ? RGB(245, 145, 45) : RGB(188, 184, 172), false);
    sprintf(buf, "Paula Rate: %s", rateNames[st.paulaRateMode]);
    DrawTextA(hdc, buf, -1, &bRate, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DrawTextA(hdc, st.eightBitDac ? "Mode: 8-BIT PAULA ON (Click)" : "Mode: CLEAN BYPASS (Click)", -1, &bDac, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT bFix = AmigaRect(14, 192, 276, 232), bLed = AmigaRect(284, 192, 546, 232);
    DrawAmigaBevel(hdc, bFix, st.a500FixedFilter ? RGB(115, 210, 145) : RGB(188, 184, 172), false);
    DrawAmigaBevel(hdc, bLed, st.ledFilterOn ? RGB(245, 105, 85) : RGB(188, 184, 172), false);
    DrawTextA(hdc, st.a500FixedFilter ? "A500 7kHz Filter: ON (Click)" : "A500 7kHz Filter: OFF (Click)", -1, &bFix, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DrawTextA(hdc, st.ledFilterOn ? "LED 4.5kHz Filter: ON (Click)" : "LED 4.5kHz Filter: OFF (Click)", -1, &bLed, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT bBuf = AmigaRect(14, 242, 276, 282), bPan = AmigaRect(284, 242, 546, 282);
    DrawAmigaBevel(hdc, bBuf, RGB(188, 184, 172), false);
    DrawAmigaBevel(hdc, bPan, RGB(188, 184, 172), false);
    sprintf(buf, "ASIO Buffer: %d samples (Click)", st.bufferFrames);
    DrawTextA(hdc, buf, -1, &bBuf, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    sprintf(buf, "Amiga Crossfeed: %d%% (Click)", (int)(st.stereoBlend * 100.0f));
    DrawTextA(hdc, buf, -1, &bPan, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    DrawAmigaBevel(hdc, AmigaRect(14, 294, 546, 354), RGB(34, 38, 44), true);
    int wL = (int)(st.peakL * 450.0f); if (wL > 450) wL = 450;
    int wR = (int)(st.peakR * 450.0f); if (wR > 450) wR = 450;
    HBRUSH hM = CreateSolidBrush(RGB(65, 235, 115));
    RECT mL = AmigaRect(80, 304, 80 + wL, 322), mR = AmigaRect(80, 328, 80 + wR, 346);
    FillRect(hdc, &mL, hM); FillRect(hdc, &mR, hM);
    DeleteObject(hM);
    SetTextColor(hdc, RGB(220, 226, 234));
    RECT tL = AmigaRect(22, 304, 74, 322), tR = AmigaRect(22, 328, 74, 346);
    DrawTextA(hdc, "PAULA L", -1, &tL, DT_LEFT | DT_SINGLELINE);
    DrawTextA(hdc, "PAULA R", -1, &tR, DT_LEFT | DT_SINGLELINE);

    SetTextColor(hdc, RGB(35, 38, 44));
    RECT rSt = AmigaRect(14, 364, 546, 386);
    DrawTextA(hdc, st.statusText, -1, &rSt, DT_LEFT | DT_SINGLELINE);
}

static LRESULT CALLBACK AmigaPanelProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AsioSample* drv = (AsioSample*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_TIMER:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        if (drv) {
            int x = (short)LOWORD(lParam), y = (short)HIWORD(lParam);
            if (y >= 94 && y <= 132 && x >= 14 && x <= 546) {
                drv->RestartAudioHardware();
            } else if (y >= 142 && y <= 182) {
                if (x <= 276) drv->amiga.paulaRateMode = (drv->amiga.paulaRateMode + 1) % 3;
                else drv->amiga.eightBitDac = !drv->amiga.eightBitDac;
            } else if (y >= 192 && y <= 232) {
                if (x <= 276) drv->amiga.a500FixedFilter = !drv->amiga.a500FixedFilter;
                else drv->amiga.ledFilterOn = !drv->amiga.ledFilterOn;
            } else if (y >= 242 && y <= 282) {
                if (x <= 276) {
                    const long sz[4] = { 128, 256, 512, 1024 };
                    int nxt = 1;
                    for (int i = 0; i < 4; ++i) if (drv->amiga.bufferFrames == sz[i]) { nxt = (i + 1) % 4; break; }
                    drv->amiga.bufferFrames = sz[nxt];
                    drv->RestartAudioHardware();
                } else {
                    drv->amiga.stereoBlend += 0.15f;
                    if (drv->amiga.stereoBlend > 0.50f) drv->amiga.stereoBlend = 0.0f;
                }
            }
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps); RECT rc; GetClientRect(hwnd, &rc);
        HDC mem = CreateCompatibleDC(hdc); HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HBITMAP old = (HBITMAP)SelectObject(mem, bmp);
        if (drv) {
            HFONT fb = CreateFontA(14,0,0,0,FW_BOLD,0,0,0,ANSI_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Tahoma");
            HFONT fs = CreateFontA(12,0,0,0,FW_NORMAL,0,0,0,ANSI_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Tahoma");
            RenderAmigaPanel(mem, drv, fb, fs);
            DeleteObject(fb); DeleteObject(fs);
        }
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem); EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        if (drv) drv->CloseAmigaControlPanel();
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

void AsioSample::OpenAmigaControlPanel(HWND parent) {
    if (hwndPanel && IsWindow(hwndPanel)) { SetWindowPos(hwndPanel, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); return; }
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc   = AmigaPanelProc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "AmigaPaulaAsioPanel";
    RegisterClassA(&wc);

    hwndPanel = CreateWindowExA(WS_EX_TOPMOST | WS_EX_NOACTIVATE, "AmigaPaulaAsioPanel", "Commodore Amiga Paula ASIO Control Panel",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                180, 140, 566, 428, NULL, NULL, wc.hInstance, NULL);
    SetWindowLongPtrA(hwndPanel, GWLP_USERDATA, (LONG_PTR)this);
    SetTimer(hwndPanel, 1, 45, NULL);
}

void AsioSample::CloseAmigaControlPanel() { hwndPanel = NULL; }

ASIOError AsioSample::controlPanel() {
    OpenAmigaControlPanel(GetForegroundWindow());
    return ASE_OK;
}

extern LONG RegisterAsioDriver(CLSID clsid, char *szdllname, char *szregname, char *szasiodesc, char *szthreadmodel);
extern LONG UnregisterAsioDriver(CLSID clsid, char *szdllname, char *szregname);

HRESULT _stdcall DllRegisterServer() {
    LONG rc = RegisterAsioDriver(CLSID_ASIO_DRIVER, "asiosample.dll", "Amiga Paula 8-Bit ASIO", "Amiga Paula 8-Bit ASIO", "Apartment");
    if (rc) {
        char errstr[128];
        sprintf(errstr, "RegisterAsioDriver failed! (%d)", rc);
        MessageBoxA(0, errstr, "Amiga Paula ASIO", MB_OK);
        return E_FAIL;
    }
    return S_OK;
}

HRESULT _stdcall DllUnregisterServer() {
    LONG rc = UnregisterAsioDriver(CLSID_ASIO_DRIVER, "asiosample.dll", "Amiga Paula 8-Bit ASIO");
    if (rc) {
        char errstr[128];
        sprintf(errstr, "UnregisterAsioDriver failed! (%d)", rc);
        MessageBoxA(0, errstr, "Amiga Paula ASIO", MB_OK);
        return E_FAIL;
    }
    return S_OK;
}
CFactoryTemplate g_Templates[1] = {
    { L"Amiga Paula 8-Bit ASIO", &CLSID_ASIO_DRIVER, AsioSample::CreateInstance }
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
