#include <winapi/dsound/idirectsoundbuffer.h>
#include <winapi/dsound/idirectsound3dlistener.h>
#include <winapi/dsound/idirectsound.h>
#include <winapi/wrapper.h>
#include <lib/audio.h>
#include <lib/thread.h>
#include <platform/config.h>
#include <algorithm>


namespace win32 { namespace dsound
{

x86::reg32 IDirectSoundBuffer::s_iDirectSoundBufferVtable = 0;

struct WAVEFORMATEX
{
    WORD  wFormatTag;
    WORD  nChannels;
    DWORD nSamplesPerSec;
    DWORD nAvgBytesPerSec;
    WORD  nBlockAlign;
    WORD  wBitsPerSample;
    WORD  cbSize;
};

// Guest size of WAVEFORMATEX (byte packed, no tail padding).
static const DWORD s_waveFormatSize = 18;

struct IDirectSoundBuffer::DSBCAPS
{
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwBufferBytes;
    DWORD dwUnlockTransferRate;
    DWORD dwPlayCpuOverhead;
};

enum DirectSoundBufferStatus
{
    DSBSTATUS_PLAYING         = 0x00000001,
    DSBSTATUS_BUFFERLOST      = 0x00000002,
    DSBSTATUS_LOOPING         = 0x00000004
};

enum DirectSoundConstants
{
    WAVE_FORMAT_PCM           = 1,
    DSBPLAY_LOOPING           = 0x00000001,
    DSBLOCK_FROMWRITECURSOR   = 0x00000001,
    DSBLOCK_ENTIREBUFFER      = 0x00000002,
    DSBSIZE_MIN               = 4,
    DSBSIZE_MAX               = 0x0FFFFFFF,
    DSBFREQUENCY_ORIGINAL     = 0,
    DSBFREQUENCY_MIN          = 100,
    DSBFREQUENCY_MAX          = 100000,
    DSBVOLUME_MIN             = -10000,
    DSBVOLUME_MAX             = 0,
    DSBPAN_LEFT               = -10000,
    DSBPAN_RIGHT              = 10000
};

DEFINE_GUID(IID_IDirectSoundBuffer,	0x279AFA85,0x4981,0x11CE,0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60);
DEFINE_GUID(IID_IDirectSound3DListener, 0x279AFA84,0x4981,0x11CE,0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60);

// Accepts PCM with 1-2 channels of 8 or 16 bits.
static HRESULT readWaveFormat(LPCWAVEFORMATEX lpwfxFormat, AudioFormat* format)
{
    const x86::reg32 channels = lpwfxFormat->nChannels;
    const x86::reg32 bits = lpwfxFormat->wBitsPerSample;
    const x86::reg32 rate = lpwfxFormat->nSamplesPerSec;
    if (lpwfxFormat->wFormatTag != WAVE_FORMAT_PCM
        || (channels != 1 && channels != 2)
        || (bits != 8 && bits != 16)
        || rate < DSBFREQUENCY_MIN || rate > DSBFREQUENCY_MAX
        || lpwfxFormat->nBlockAlign != channels * bits / 8)
        return DSERR_BADFORMAT;
    format->channels = channels;
    format->bitsPerSample = bits;
    format->sampleRate = rate;
    return DS_OK;
}

HRESULT IDirectSoundBuffer::readDescription(WinApplication* app, LPCDSBUFFERDESC lpcDSBufferDesc, AudioFormat* format, DWORD* bufferBytes)
{
    if (!lpcDSBufferDesc || !lpcDSBufferDesc->validSize())
        return DSERR_INVALIDPARAM;
    if (lpcDSBufferDesc->dwFlags & DSBCAPS_PRIMARYBUFFER)
    {
        *format = AudioDevice::s_outputFormat;
        *bufferBytes = AudioBuffer::s_primaryBufferBytes;
        return DS_OK;
    }
    if (!lpcDSBufferDesc->lpwfxFormat)
        return DSERR_INVALIDPARAM;
    const HRESULT result = readWaveFormat(&app->getMemory<WAVEFORMATEX>(lpcDSBufferDesc->lpwfxFormat), format);
    if (result != DS_OK)
        return result;
    const DWORD bytes = lpcDSBufferDesc->dwBufferBytes;
    if (bytes < DSBSIZE_MIN || bytes > DSBSIZE_MAX)
        return DSERR_INVALIDPARAM;
    // Rounded up to whole frames.
    const DWORD frameBytes = format->frameBytes();
    *bufferBytes = (bytes + frameBytes - 1) / frameBytes * frameBytes;
    return DS_OK;
}

IDirectSoundBuffer::IDirectSoundBuffer(WinApplication* app, AudioDevice* device, DWORD bufferBytes, const AudioFormat& format, bool primary)
    :   IUnknown(IID_IDirectSoundBuffer)
{
    m_vtable = s_iDirectSoundBufferVtable;
    m_resource = new AudioBuffer(device, app, bufferBytes, format, primary);
    app->allocateResource(m_resource);
}

AudioBuffer* IDirectSoundBuffer::buffer() const
{
    return static_cast<AudioBuffer*>(m_resource);
}

BOOL IDirectSoundBuffer::QueryInterface(WinApplication* app, x86::CPU& cpu,
                                        REFGUID refiid, x86::reg32* pvvObject)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(refiid);
    if (*refiid == IID_IDirectSoundBuffer || com::isUnknown(*refiid))
    {
        *pvvObject = ComGetIndex(app, this);
        m_refCount ++;
        return 0;
    }
    else if (*refiid == IID_IDirectSound3DListener)
    {
        *pvvObject = com::ComAlloc(app);
        new (&app->getMemory<void>(*pvvObject)) IDirectSound3DListener(this);
        return 0;
    }
    else
    {
        *pvvObject = 0;
        return 0x80004002;
    }
}

HRESULT IDirectSoundBuffer::GetCaps(WinApplication* app, x86::CPU& cpu, LPDSBCAPS lpDSBufferCaps)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!lpDSBufferCaps || lpDSBufferCaps->dwSize != sizeof(DSBCAPS))
        return DSERR_INVALIDPARAM;
    lpDSBufferCaps->dwFlags = DSBCAPS_GETCURRENTPOSITION2|DSBCAPS_CTRLALL;
    if (buffer()->primary())
        lpDSBufferCaps->dwFlags |= DSBCAPS_LOCHARDWARE;
    else
        lpDSBufferCaps->dwFlags |= DSBCAPS_LOCSOFTWARE;
    lpDSBufferCaps->dwBufferBytes = buffer()->bufferSize();
    lpDSBufferCaps->dwUnlockTransferRate = 0;
    lpDSBufferCaps->dwPlayCpuOverhead = 0;
    return DS_OK;
}

// Play cursor is the next byte the mixer reads; write cursor leads by a safety cushion on looping secondary streams
// (as on Windows DirectSound) so brief audio-thread stalls under heavy SFX bursts do not underrun the ring buffer.
HRESULT IDirectSoundBuffer::GetCurrentPosition(WinApplication* app, x86::CPU& cpu, LPDWORD lpdwCurrentPlayCursor, LPDWORD lpdwCurrentWriteCursor)
{
    RC_USE(app);
    RC_USE(cpu);
    AudioBuffer* audio = buffer();
    const x86::reg32 position = audio->position();
    if (lpdwCurrentPlayCursor)
        *lpdwCurrentPlayCursor = position;
    if (lpdwCurrentWriteCursor)
    {
        x86::reg32 writePos = position;
        if (!audio->primary() && audio->looping() && audio->playing())
        {
            static pf::LazyInt s_leadMs_setting;
            const int leadMs = std::min(std::max(s_leadMs_setting.get("audio_write_lead_ms", 60), 0), 200);
            const x86::reg32 size = audio->bufferSize();
            const AudioFormat& fmt = audio->format();
            const x86::reg32 frameBytes = fmt.frameBytes();
            if (leadMs > 0 && frameBytes && size >= frameBytes * 4)
            {
                const x86::reg32 leadFrames = (fmt.sampleRate * x86::reg32(leadMs)) / 1000u;
                x86::reg32 leadBytes = leadFrames * frameBytes;
                const x86::reg32 maxLead = (size / 4u) / frameBytes * frameBytes;
                if (leadBytes > maxLead)
                    leadBytes = maxLead;
                writePos = (position + leadBytes) % size;
            }
        }
        *lpdwCurrentWriteCursor = writePos;
    }
    return DS_OK;
}

HRESULT IDirectSoundBuffer::GetFormat(WinApplication* app, x86::CPU& cpu, LPWAVEFORMATEX lpwfxFormat, DWORD dwSizeAllocated, LPDWORD lpdwSizeWritten)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!lpwfxFormat)
    {
        if (!lpdwSizeWritten)
            return DSERR_INVALIDPARAM;
        *lpdwSizeWritten = s_waveFormatSize;
        return DS_OK;
    }
    if (dwSizeAllocated < s_waveFormatSize)
    {
        if (lpdwSizeWritten)
            *lpdwSizeWritten = 0;
        return DSERR_INVALIDPARAM;
    }
    const AudioFormat& format = buffer()->format();
    lpwfxFormat->wFormatTag = WAVE_FORMAT_PCM;
    lpwfxFormat->nChannels = WORD(format.channels);
    lpwfxFormat->nSamplesPerSec = format.sampleRate;
    lpwfxFormat->nAvgBytesPerSec = format.sampleRate * format.frameBytes();
    lpwfxFormat->nBlockAlign = WORD(format.frameBytes());
    lpwfxFormat->wBitsPerSample = WORD(format.bitsPerSample);
    lpwfxFormat->cbSize = 0;
    if (lpdwSizeWritten)
        *lpdwSizeWritten = s_waveFormatSize;
    return DS_OK;
}

HRESULT IDirectSoundBuffer::GetVolume(WinApplication* app, x86::CPU& cpu, LPLONG lplVolume)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!lplVolume)
        return DSERR_INVALIDPARAM;
    *lplVolume = buffer()->volume();
    return DS_OK;
}

HRESULT IDirectSoundBuffer::GetPan(WinApplication* app, x86::CPU& cpu, LPLONG lplpan)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!lplpan)
        return DSERR_INVALIDPARAM;
    *lplpan = buffer()->pan();
    return DS_OK;
}

HRESULT IDirectSoundBuffer::GetFrequency(WinApplication* app, x86::CPU& cpu, LPDWORD lpdwFrequency)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!lpdwFrequency)
        return DSERR_INVALIDPARAM;
    if (buffer()->primary())
        return DSERR_CONTROLUNAVAIL;
    *lpdwFrequency = buffer()->frequency();
    return DS_OK;
}

HRESULT IDirectSoundBuffer::GetStatus(WinApplication* app, x86::CPU& cpu, LPDWORD lpdwStatus)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!lpdwStatus)
        return DSERR_INVALIDPARAM;
    DWORD status = 0;
    if (buffer()->playing())
        status = buffer()->looping() ? DSBSTATUS_PLAYING|DSBSTATUS_LOOPING : DSBSTATUS_PLAYING;
    *lpdwStatus = status;
    return DS_OK;
}

// Buffers are initialised by IDirectSound::CreateSoundBuffer.
HRESULT IDirectSoundBuffer::Initialize(WinApplication* app, x86::CPU& cpu, LPDIRECTSOUND lpDirectSound, LPCDSBUFFERDESC lpcDSBufferDesc)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(lpDirectSound);
    RC_USE(lpcDSBufferDesc);
    return DSERR_ALREADYINITIALIZED;
}

HRESULT IDirectSoundBuffer::Lock(WinApplication* app, x86::CPU& cpu, DWORD dwOffset, DWORD dwBytes,
                                 Packed<void>* ppvAudioPtr1, LPDWORD pdwAudioBytes1, Packed<void>* ppvAudioPtr2, LPDWORD pdwAudioBytes2, DWORD dwFlags)
{
    RC_USE(app);
    RC_USE(cpu);
    AudioBuffer* audio = buffer();
    const x86::reg32 bufferSize = audio->bufferSize();
    if (dwFlags & DSBLOCK_FROMWRITECURSOR)
        dwOffset = audio->position();
    if (dwFlags & DSBLOCK_ENTIREBUFFER)
        dwBytes = bufferSize;
    if (!ppvAudioPtr1 || !pdwAudioBytes1 || dwOffset >= bufferSize || dwBytes > bufferSize)
        return DSERR_INVALIDPARAM;
    const x86::reg32 memory = audio->lock();
    const x86::reg32 firstBytes = std::min(dwBytes, bufferSize - dwOffset);
    *ppvAudioPtr1 = Packed<void>(memory + dwOffset);
    *pdwAudioBytes1 = firstBytes;
    if (ppvAudioPtr2)
        *ppvAudioPtr2 = Packed<void>(dwBytes > firstBytes ? memory : 0);
    if (pdwAudioBytes2)
        *pdwAudioBytes2 = ppvAudioPtr2 ? dwBytes - firstBytes : 0;
    return DS_OK;
}

HRESULT IDirectSoundBuffer::Play(WinApplication* app, x86::CPU& cpu, DWORD dwReserved1, DWORD dwReserved2, DWORD dwFlags)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(dwReserved1);
    RC_USE(dwReserved2);
    buffer()->play((dwFlags & DSBPLAY_LOOPING) != 0);
    return DS_OK;
}

HRESULT IDirectSoundBuffer::SetCurrentPosition(WinApplication* app, x86::CPU& cpu, DWORD dwNewPosition)
{
    RC_USE(app);
    RC_USE(cpu);
    if (buffer()->primary())
        return DSERR_INVALIDCALL;
    if (dwNewPosition >= buffer()->bufferSize())
        return DSERR_INVALIDPARAM;
    buffer()->setPosition(dwNewPosition);
    return DS_OK;
}

HRESULT IDirectSoundBuffer::SetFormat(WinApplication* app, x86::CPU& cpu, LPCWAVEFORMATEX lpcfxFormat)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!buffer()->primary())
        return DSERR_INVALIDCALL;
    if (!lpcfxFormat)
        return DSERR_INVALIDPARAM;
    AudioFormat format;
    const HRESULT result = readWaveFormat(lpcfxFormat, &format);
    if (result != DS_OK)
        return result;
    buffer()->setFormat(format);
    return DS_OK;
}

HRESULT IDirectSoundBuffer::SetVolume(WinApplication* app, x86::CPU& cpu, LONG lVolume)
{
    RC_USE(app);
    RC_USE(cpu);
    if (lVolume < DSBVOLUME_MIN || lVolume > DSBVOLUME_MAX)
        return DSERR_INVALIDPARAM;
    buffer()->setVolume(lVolume);
    return DS_OK;
}

HRESULT IDirectSoundBuffer::SetPan(WinApplication* app, x86::CPU& cpu, LONG lPan)
{
    RC_USE(app);
    RC_USE(cpu);
    if (lPan < DSBPAN_LEFT || lPan > DSBPAN_RIGHT)
        return DSERR_INVALIDPARAM;
    buffer()->setPan(lPan);
    return DS_OK;
}

HRESULT IDirectSoundBuffer::SetFrequency(WinApplication* app, x86::CPU& cpu, DWORD dwFrequency)
{
    RC_USE(app);
    RC_USE(cpu);
    if (buffer()->primary())
        return DSERR_CONTROLUNAVAIL;
    if (dwFrequency != DSBFREQUENCY_ORIGINAL && (dwFrequency < DSBFREQUENCY_MIN || dwFrequency > DSBFREQUENCY_MAX))
        return DSERR_INVALIDPARAM;
    buffer()->setFrequency(dwFrequency);
    return DS_OK;
}

HRESULT IDirectSoundBuffer::Stop(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    buffer()->stop();
    return DS_OK;
}

HRESULT IDirectSoundBuffer::Unlock(WinApplication* app, x86::CPU& cpu, Packed<void> pvAudioPtr1, DWORD dwAudioBytes1, Packed<void> pvAudioPtr2, DWORD dwAudioBytes2)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(pvAudioPtr1);
    RC_USE(dwAudioBytes1);
    RC_USE(pvAudioPtr2);
    RC_USE(dwAudioBytes2);
    buffer()->unlock();
    return DS_OK;
}

// Buffer memory is never lost.
HRESULT IDirectSoundBuffer::Restore(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return DS_OK;
}

x86::reg32 IDirectSoundBuffer::init(WinApplication *app, x86::reg32 memblockIndex, x86::reg8* memBlock)
{
    x86::reg32* vtable = reinterpret_cast<x86::reg32*>(memBlock);
    app->registerMethod(0x400068, {"IDirectSoundBuffer::QueryInterface", &Wrapper<decltype(&IDirectSoundBuffer::QueryInterface), &IDirectSoundBuffer::QueryInterface>::stdcall});
    app->registerMethod(0x400069, {"IDirectSoundBuffer::GetCaps", &Wrapper<decltype(&IDirectSoundBuffer::GetCaps), &IDirectSoundBuffer::GetCaps>::stdcall});
    app->registerMethod(0x40006a, {"IDirectSoundBuffer::GetCurrentPosition", &Wrapper<decltype(&IDirectSoundBuffer::GetCurrentPosition), &IDirectSoundBuffer::GetCurrentPosition>::stdcall});
    app->registerMethod(0x40006b, {"IDirectSoundBuffer::GetFormat", &Wrapper<decltype(&IDirectSoundBuffer::GetFormat), &IDirectSoundBuffer::GetFormat>::stdcall});
    app->registerMethod(0x40006c, {"IDirectSoundBuffer::GetVolume", &Wrapper<decltype(&IDirectSoundBuffer::GetVolume), &IDirectSoundBuffer::GetVolume>::stdcall});
    app->registerMethod(0x40006d, {"IDirectSoundBuffer::GetPan", &Wrapper<decltype(&IDirectSoundBuffer::GetPan), &IDirectSoundBuffer::GetPan>::stdcall});
    app->registerMethod(0x40006e, {"IDirectSoundBuffer::GetFrequency", &Wrapper<decltype(&IDirectSoundBuffer::GetFrequency), &IDirectSoundBuffer::GetFrequency>::stdcall});
    app->registerMethod(0x40006f, {"IDirectSoundBuffer::GetStatus", &Wrapper<decltype(&IDirectSoundBuffer::GetStatus), &IDirectSoundBuffer::GetStatus>::stdcall});
    app->registerMethod(0x400070, {"IDirectSoundBuffer::Initialize", &Wrapper<decltype(&IDirectSoundBuffer::Initialize), &IDirectSoundBuffer::Initialize>::stdcall});
    app->registerMethod(0x400071, {"IDirectSoundBuffer::Lock", &Wrapper<decltype(&IDirectSoundBuffer::Lock), &IDirectSoundBuffer::Lock>::stdcall});
    app->registerMethod(0x400072, {"IDirectSoundBuffer::Play", &Wrapper<decltype(&IDirectSoundBuffer::Play), &IDirectSoundBuffer::Play>::stdcall});
    app->registerMethod(0x400073, {"IDirectSoundBuffer::SetCurrentPosition", &Wrapper<decltype(&IDirectSoundBuffer::SetCurrentPosition), &IDirectSoundBuffer::SetCurrentPosition>::stdcall});
    app->registerMethod(0x400074, {"IDirectSoundBuffer::SetFormat", &Wrapper<decltype(&IDirectSoundBuffer::SetFormat), &IDirectSoundBuffer::SetFormat>::stdcall});
    app->registerMethod(0x400075, {"IDirectSoundBuffer::SetVolume", &Wrapper<decltype(&IDirectSoundBuffer::SetVolume), &IDirectSoundBuffer::SetVolume>::stdcall});
    app->registerMethod(0x400076, {"IDirectSoundBuffer::SetPan", &Wrapper<decltype(&IDirectSoundBuffer::SetPan), &IDirectSoundBuffer::SetPan>::stdcall});
    app->registerMethod(0x400077, {"IDirectSoundBuffer::SetFrequency", &Wrapper<decltype(&IDirectSoundBuffer::SetFrequency), &IDirectSoundBuffer::SetFrequency>::stdcall});
    app->registerMethod(0x400078, {"IDirectSoundBuffer::Stop", &Wrapper<decltype(&IDirectSoundBuffer::Stop), &IDirectSoundBuffer::Stop>::stdcall});
    app->registerMethod(0x400079, {"IDirectSoundBuffer::Unlock", &Wrapper<decltype(&IDirectSoundBuffer::Unlock), &IDirectSoundBuffer::Unlock>::stdcall});
    app->registerMethod(0x40007a, {"IDirectSoundBuffer::Restore", &Wrapper<decltype(&IDirectSoundBuffer::Restore), &IDirectSoundBuffer::Restore>::stdcall});

    s_iDirectSoundBufferVtable = memblockIndex;
    vtable[0] = 0x400068;    // IDirectSoundBuffer_QueryInterface
    vtable[1] = 0x400001;    // IUnknown_AddRef
    vtable[2] = 0x400002;    // IUnknown_Release
    vtable[3] = 0x400069;    // IDirectSoundBuffer_GetCaps
    vtable[4] = 0x40006a;    // IDirectSoundBuffer_GetCurrentPosition
    vtable[5] = 0x40006b;    // IDirectSoundBuffer_GetFormat
    vtable[6] = 0x40006c;    // IDirectSoundBuffer_GetVolume
    vtable[7] = 0x40006d;    // IDirectSoundBuffer_GetPan
    vtable[8] = 0x40006e;    // IDirectSoundBuffer_GetFrequency
    vtable[9] = 0x40006f;    // IDirectSoundBuffer_GetStatus
    vtable[10] = 0x400070;   // IDirectSoundBuffer_Initialize
    vtable[11] = 0x400071;   // IDirectSoundBuffer_Lock
    vtable[12] = 0x400072;   // IDirectSoundBuffer_Play
    vtable[13] = 0x400073;   // IDirectSoundBuffer_SetCurrentPosition
    vtable[14] = 0x400074;   // IDirectSoundBuffer_SetFormat
    vtable[15] = 0x400075;   // IDirectSoundBuffer_SetVolume
    vtable[16] = 0x400076;   // IDirectSoundBuffer_SetPan
    vtable[17] = 0x400077;   // IDirectSoundBuffer_SetFrequency
    vtable[18] = 0x400078;   // IDirectSoundBuffer_Stop
    vtable[19] = 0x400079;   // IDirectSoundBuffer_Unlock
    vtable[20] = 0x40007a;   // IDirectSoundBuffer_Restore
    return 21 * sizeof(x86::reg32);
}

}}
