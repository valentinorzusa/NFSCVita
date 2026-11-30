#include <lib/audio.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <psp2/audioout.h>
#include <arm_neon.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace win32
{

namespace
{

// Hundredths of a decibel to a Q15 gain; -10000 and below is silence.
x86::sreg32 attenuationToGain(x86::sreg32 hundredthsDb)
{
    if (hundredthsDb <= -10000)
        return 0;
    if (hundredthsDb >= 0)
        return AudioDevice::s_unityGain;
    return x86::sreg32(std::pow(10.0f, float(hundredthsDb) / 2000.0f) * float(AudioDevice::s_unityGain) + 0.5f);
}

inline x86::sreg32 sampleValue(x86::reg8 sample)    { return (x86::sreg32(sample) - 128) * 256; }
inline x86::sreg32 sampleValue(x86::sreg16 sample)  { return sample; }

// Mixes up to `frames` output frames from at most `available` source frames starting at `index` in a
// ring of `ringFrames`, interpolating linearly between source frames. Advances index and phase and
// returns the number of source frames consumed.
template <typename Sample, x86::reg32 Channels>
x86::reg32 mixFrames(const Sample* ring, x86::reg32 ringFrames, x86::reg32& index, x86::reg32 available,
                     x86::reg32& phase, x86::reg32 step, x86::sreg32 gainLeft, x86::sreg32 gainRight,
                     x86::sreg32* out, x86::reg32 frames)
{
    x86::reg32 consumed = 0;
    for (x86::reg32 i = 0; i < frames && consumed < available; ++i, out += AudioDevice::s_channelCount)
    {
        const Sample* current = ring + index * Channels;
        const Sample* next = current;
        if (consumed + 1 < available)
            next = index + 1 == ringFrames ? ring : current + Channels;
        const x86::sreg32 fraction = x86::sreg32(phase >> 1);
        x86::sreg32 left = sampleValue(current[0]);
        left += ((sampleValue(next[0]) - left) * fraction) >> 15;
        x86::sreg32 right = left;
        if constexpr (Channels == 2)
        {
            right = sampleValue(current[1]);
            right += ((sampleValue(next[1]) - right) * fraction) >> 15;
        }
        out[0] += (left * gainLeft) >> 15;
        out[1] += (right * gainRight) >> 15;

        phase += step;
        x86::reg32 advance = phase >> 16;
        phase &= 0xffff;
        if (advance > available - consumed)
        {
            advance = available - consumed;
            phase = 0;
        }
        consumed += advance;
        index += advance;
        while (index >= ringFrames)
            index -= ringFrames;
    }
    return consumed;
}

// Advances index and phase like mixFrames without reading samples.
x86::reg32 skipFrames(x86::reg32 ringFrames, x86::reg32& index, x86::reg32 available,
                      x86::reg32& phase, x86::reg32 step, x86::reg32 frames)
{
    const x86::reg64 end = x86::reg64(phase) + x86::reg64(step) * frames;
    x86::reg32 consumed = x86::reg32(end >> 16);
    phase = x86::reg32(end & 0xffff);
    if (consumed >= available)
    {
        consumed = available;
        phase = 0;
    }
    index = (index + consumed) % ringFrames;
    return consumed;
}

// Rates SceAudioOut accepts on a BGM port.
const x86::reg32 s_portRates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
const x86::reg32 s_fallbackRate = 48000;
// Output block length.
const x86::reg32 s_blockMs = 20;

constexpr float kPi = 3.14159265358979323846f;

inline float softClipSample(float s)
{
    constexpr float kThreshold = 0.80f;
    constexpr float kHeadroom = 0.185f; // strict asymptote 0.985 -> +/-32276, C1 smooth join at 0.80
    const float a = std::fabs(s);
    if (a <= kThreshold)
        return s;
    const float e = a - kThreshold;
    const float y = kThreshold + kHeadroom * (e / (kHeadroom + e));
    return s >= 0.0f ? y : -y;
}

inline float flushTiny(float v)
{
    return std::fabs(v) < 1e-12f ? 0.0f : v;
}

}

void AudioDevice::Biquad::setIdentity()
{
    b0 = 1.0f;
    b1 = 0.0f;
    b2 = 0.0f;
    na1 = 0.0f;
    na2 = 0.0f;
    s1[0] = s1[1] = 0.0f;
    s2[0] = s2[1] = 0.0f;
}

void AudioDevice::Biquad::setHighPass(float fs, float f0, float Q)
{
    const float fc = std::min(f0, 0.42f * fs);
    const float w0 = 2.0f * kPi * fc / fs;
    const float cosw = std::cos(w0);
    const float sinw = std::sin(w0);
    const float alpha = sinw / (2.0f * Q);
    const float invA0 = 1.0f / (1.0f + alpha);
    b0 = (1.0f + cosw) * 0.5f * invA0;
    b1 = -(1.0f + cosw) * invA0;
    b2 = b0;
    na1 = (2.0f * cosw) * invA0;
    na2 = -(1.0f - alpha) * invA0;
    s1[0] = s1[1] = 0.0f;
    s2[0] = s2[1] = 0.0f;
}

void AudioDevice::Biquad::setPeak(float fs, float f0, float Q, float gainDb)
{
    const float fc = std::min(f0, 0.42f * fs);
    const float w0 = 2.0f * kPi * fc / fs;
    const float cosw = std::cos(w0);
    const float sinw = std::sin(w0);
    const float A = std::pow(10.0f, gainDb / 40.0f);
    const float alpha = sinw / (2.0f * Q);
    const float invA0 = 1.0f / (1.0f + alpha / A);
    b0 = (1.0f + alpha * A) * invA0;
    b1 = (-2.0f * cosw) * invA0;
    b2 = (1.0f - alpha * A) * invA0;
    na1 = (2.0f * cosw) * invA0;
    na2 = -(1.0f - alpha / A) * invA0;
    s1[0] = s1[1] = 0.0f;
    s2[0] = s2[1] = 0.0f;
}

void AudioDevice::Biquad::setHighShelf(float fs, float f0, float Q, float gainDb)
{
    const float fc = std::min(f0, 0.42f * fs);
    const float w0 = 2.0f * kPi * fc / fs;
    const float cosw = std::cos(w0);
    const float sinw = std::sin(w0);
    const float A = std::pow(10.0f, gainDb / 40.0f);
    const float alpha = sinw / (2.0f * Q);
    const float twoSqrtAAlpha = 2.0f * std::sqrt(A) * alpha;
    const float invA0 = 1.0f / ((A + 1.0f) - (A - 1.0f) * cosw + twoSqrtAAlpha);
    b0 = A * ((A + 1.0f) + (A - 1.0f) * cosw + twoSqrtAAlpha) * invA0;
    b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cosw) * invA0;
    b2 = A * ((A + 1.0f) + (A - 1.0f) * cosw - twoSqrtAAlpha) * invA0;
    na1 = -2.0f * ((A - 1.0f) - (A + 1.0f) * cosw) * invA0;
    na2 = -((A + 1.0f) - (A - 1.0f) * cosw - twoSqrtAAlpha) * invA0;
    s1[0] = s1[1] = 0.0f;
    s2[0] = s2[1] = 0.0f;
}

void AudioDevice::SpeakerDsp::initFromConfig()
{
    eqEnabled = pf::Config::getBool("speaker_eq", true);
    const float rawBoost = float(std::atof(pf::Config::getString("audio_boost", "4.5")));
    boostDb = std::max(0.0f, std::min(9.0f, rawBoost));
    makeupGain = std::pow(10.0f, boostDb / 20.0f);
    active = eqEnabled || boostDb > 0.0f;
    stage4Active = false;
    limAtk = 0.0f;
    limRel = 0.0f;
    limEnv = 0.0f;
    for (int i = 0; i < 4; ++i)
        stages[i].setIdentity();
    pf::logInfo("audio: speaker_eq=%s, audio_boost=%.1f dB (dsp %s)",
                eqEnabled ? "on" : "off", double(boostDb), active ? "active" : "bypassed");
}

void AudioDevice::SpeakerDsp::configure(x86::reg32 sampleRate)
{
    const float fs = float(sampleRate > 0 ? sampleRate : s_defaultRate);
    // Stage 1: Butterworth HPF 150 Hz (strips sub-bass Vita micro-speakers cannot reproduce, freeing headroom).
    stages[0].setHighPass(fs, 150.0f, 0.70710678f);
    // Stage 2: Upper-bass warmth/punch +4.5 dB @ 250 Hz (replaces lost sub-bass with audible psychoacoustic punch).
    stages[1].setPeak(fs, 250.0f, 1.00f, 4.5f);
    // Stage 3: Midrange/presence body +2.5 dB @ 2200 Hz (engine bite, vocals, music clarity without harsh 4 kHz skid).
    stages[2].setPeak(fs, 2200.0f, 0.75f, 2.5f);
    // Stage 4: High-shelf +2.0 dB @ 5500 Hz (compensates Vita speaker HF rolloff & 24 kHz linear resampler droop).
    stage4Active = sampleRate >= 16000;
    if (stage4Active)
        stages[3].setHighShelf(fs, 5500.0f, 0.70710678f, 2.0f);
    else
        stages[3].setIdentity();
    limAtk = 1.0f - std::exp(-1.0f / (fs * 0.002f));
    limRel = 1.0f - std::exp(-1.0f / (fs * 0.080f));
    limEnv = 0.0f;
}

void AudioDevice::SpeakerDsp::process(const x86::sreg32* in, x86::sreg16* out, x86::reg32 frames)
{
    constexpr float kInvScale = 1.0f / 32768.0f;
    constexpr float kLimThresh = 0.72f;
    constexpr float kLimSlope = 0.15f;

    float32x2_t s1_0 = vld1_f32(stages[0].s1), s2_0 = vld1_f32(stages[0].s2);
    float32x2_t s1_1 = vld1_f32(stages[1].s1), s2_1 = vld1_f32(stages[1].s2);
    float32x2_t s1_2 = vld1_f32(stages[2].s1), s2_2 = vld1_f32(stages[2].s2);
    float32x2_t s1_3 = vld1_f32(stages[3].s1), s2_3 = vld1_f32(stages[3].s2);
    float env = limEnv;

    const bool runEq = eqEnabled;
    const bool runStage4 = runEq && stage4Active;
    const float gain = makeupGain;
    const float atk = limAtk;
    const float rel = limRel;

    for (x86::reg32 i = 0; i < frames; ++i)
    {
        const int32x2_t raw = vld1_s32(reinterpret_cast<const int32_t*>(in + i * 2));
        float32x2_t x = vmul_n_f32(vcvt_f32_s32(raw), kInvScale);

        if (runEq)
        {
            // Stage 1: HPF 150 Hz
            {
                const float32x2_t y = vmla_n_f32(s1_0, x, stages[0].b0);
                s1_0 = vmla_n_f32(vmla_n_f32(s2_0, x, stages[0].b1), y, stages[0].na1);
                s2_0 = vmla_n_f32(vmul_n_f32(x, stages[0].b2), y, stages[0].na2);
                x = y;
            }
            // Stage 2: Peak 250 Hz +4.5 dB
            {
                const float32x2_t y = vmla_n_f32(s1_1, x, stages[1].b0);
                s1_1 = vmla_n_f32(vmla_n_f32(s2_1, x, stages[1].b1), y, stages[1].na1);
                s2_1 = vmla_n_f32(vmul_n_f32(x, stages[1].b2), y, stages[1].na2);
                x = y;
            }
            // Stage 3: Peak 2200 Hz +2.5 dB
            {
                const float32x2_t y = vmla_n_f32(s1_2, x, stages[2].b0);
                s1_2 = vmla_n_f32(vmla_n_f32(s2_2, x, stages[2].b1), y, stages[2].na1);
                s2_2 = vmla_n_f32(vmul_n_f32(x, stages[2].b2), y, stages[2].na2);
                x = y;
            }
            // Stage 4: High-Shelf 5500 Hz +2.0 dB
            if (runStage4)
            {
                const float32x2_t y = vmla_n_f32(s1_3, x, stages[3].b0);
                s1_3 = vmla_n_f32(vmla_n_f32(s2_3, x, stages[3].b1), y, stages[3].na1);
                s2_3 = vmla_n_f32(vmul_n_f32(x, stages[3].b2), y, stages[3].na2);
                x = y;
            }
        }

        x = vmul_n_f32(x, gain);
        float l = vget_lane_f32(x, 0);
        float r = vget_lane_f32(x, 1);

        // Stage 5: Stereo-linked feed-forward peak limiter (prevents image shift & pumping).
        const float p = std::max(std::fabs(l), std::fabs(r));
        env += ((p > env) ? atk : rel) * (p - env);
        if (env > kLimThresh)
        {
            const float g = (kLimThresh + (env - kLimThresh) * kLimSlope) / env;
            l *= g;
            r *= g;
        }

        // Stage 6: C1 rational soft-clipper safety ceiling (strictly within +/-0.985 -> +/-32276).
        l = softClipSample(l);
        r = softClipSample(r);

        const int32_t il = int32_t(l * 32768.0f + (l >= 0.0f ? 0.5f : -0.5f));
        const int32_t ir = int32_t(r * 32768.0f + (r >= 0.0f ? 0.5f : -0.5f));
        out[i * 2 + 0] = x86::sreg16(il > 32767 ? 32767 : (il < -32768 ? -32768 : il));
        out[i * 2 + 1] = x86::sreg16(ir > 32767 ? 32767 : (ir < -32768 ? -32768 : ir));
    }

    if (runEq)
    {
        vst1_f32(stages[0].s1, s1_0); vst1_f32(stages[0].s2, s2_0);
        vst1_f32(stages[1].s1, s1_1); vst1_f32(stages[1].s2, s2_1);
        vst1_f32(stages[2].s1, s1_2); vst1_f32(stages[2].s2, s2_2);
        vst1_f32(stages[3].s1, s1_3); vst1_f32(stages[3].s2, s2_3);
        for (int s = 0; s < 4; ++s)
        {
            stages[s].s1[0] = flushTiny(stages[s].s1[0]);
            stages[s].s1[1] = flushTiny(stages[s].s1[1]);
            stages[s].s2[0] = flushTiny(stages[s].s2[0]);
            stages[s].s2[1] = flushTiny(stages[s].s2[1]);
        }
    }
    limEnv = flushTiny(env);
}

AudioDevice::AudioDevice()
    :   m_port(-1)
    ,   m_mutex("audio", false)
    ,   m_rate(0)
    ,   m_grain(0)
    ,   m_requestedRate(s_defaultRate)
    ,   m_running(false)
    ,   m_thread(nullptr)
{
    m_masterGain[0] = s_unityGain;
    m_masterGain[1] = s_unityGain;
    m_dsp.initFromConfig();
    if (!configurePort(portRate(s_defaultRate)))
        return;
    m_running = true;
    m_thread = new pf::Thread("audio",&threadEntry, this, pf::Thread::PriorityHigh, 64 * 1024,
                              pf::cores::mask(pf::cores::Audio));
    m_thread->start();
}

AudioDevice::~AudioDevice()
{
    if (m_thread)
    {
        m_running = false;
        m_thread->join();
        delete m_thread;
    }
    if (m_port >= 0)
    {
        sceAudioOutOutput(m_port, nullptr);
        sceAudioOutReleasePort(m_port);
    }
}

x86::reg32 AudioDevice::portRate(x86::reg32 sampleRate)
{
    for (x86::reg32 rate : s_portRates)
    {
        if (rate == sampleRate)
            return rate;
    }
    return s_fallbackRate;
}

// A multiple of 64 frames (SceAudioOut granularity) close to s_blockMs.
x86::reg32 AudioDevice::grainFrames(x86::reg32 sampleRate)
{
    const x86::reg32 frames = (sampleRate * s_blockMs / 1000 + 63) & ~63u;
    return std::min(std::max<x86::reg32>(frames, SCE_AUDIO_MIN_LEN), s_maxGrain);
}

// Opens the port, or changes its rate. Audio thread, or the constructor before it starts.
bool AudioDevice::configurePort(x86::reg32 rate)
{
    const x86::reg32 grain = grainFrames(rate);
    int result;
    if (m_port < 0)
    {
        result = m_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
        if (m_port >= 0)
        {
            int volume[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
            sceAudioOutSetVolume(m_port, SceAudioOutChannelFlag(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH),
                                 volume);
            if (m_dsp.active)
                sceAudioOutSetAlcMode(SCE_AUDIO_ALC_OFF);
        }
    }
    else
    {
        result = sceAudioOutSetConfig(m_port, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
    }
    if (result < 0)
    {
        pf::logError("audio: output at %u Hz failed: 0x%08x", rate, result);
        return false;
    }
    m_dsp.configure(rate);
    pf::LockGuard guard(m_mutex);
    m_rate = rate;
    m_grain = grain;
    pf::logInfo("audio: output %u Hz, %u frames per block", rate, grain);
    return true;
}

void AudioDevice::setOutputRate(x86::reg32 sampleRate)
{
    m_requestedRate.store(sampleRate);
}

void AudioDevice::play(AudioBuffer* buffer, bool looping)
{
    pf::LockGuard guard(m_mutex);
    buffer->m_looping = looping;
    if (!buffer->m_playing)
    {
        buffer->m_playing = true;
        m_playingBuffers.push_back(buffer);
    }
}

void AudioDevice::stop(AudioBuffer* buffer)
{
    pf::LockGuard guard(m_mutex);
    buffer->m_playing = false;
    m_playingBuffers.erase(std::remove(m_playingBuffers.begin(), m_playingBuffers.end(), buffer), m_playingBuffers.end());
}

int AudioDevice::threadEntry(void* self)
{
    if (pf::perf::enabled())
        pf::perf::trackThread("audio");
    static_cast<AudioDevice*>(self)->run();
    return 0;
}

// sceAudioOutOutput returns once the port has room for the block, so the loop runs at the output rate and the
// buffers' play cursors advance in real time.
void AudioDevice::run()
{
    // timing_log: output level and playing buffers about every 5 s.
    const bool levels = pf::perf::enabled();
    x86::reg32 levelFrames = 0;
    x86::reg32 peak = 0;
    double squares = 0.0;
    x86::reg32 fullScale = 0;
    x86::reg32 saturated = 0;
    while (m_running)
    {
        const x86::reg32 wanted = portRate(m_requestedRate.load());
        if (wanted != m_rate && !configurePort(wanted) && wanted != s_fallbackRate)
            configurePort(s_fallbackRate);
        const x86::reg32 samples = m_grain * s_channelCount;
        memset(m_accumulator, 0, samples * sizeof(m_accumulator[0]));
        {
            pf::LockGuard guard(m_mutex);
            for (std::vector<AudioBuffer*>::iterator it = m_playingBuffers.begin(); it != m_playingBuffers.end();)
            {
                if ((*it)->mixInto(m_accumulator, m_grain, m_rate, m_masterGain))
                    ++it;
                else
                    it = m_playingBuffers.erase(it);
            }
        }
        if (m_dsp.active)
        {
            m_dsp.process(m_accumulator, m_output, m_grain);
        }
        else
        {
            for (x86::reg32 i = 0; i < samples; ++i)
            {
                x86::sreg32 v = m_accumulator[i];
                m_output[i] = x86::sreg16(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
            }
        }
        if (levels)
        {
            size_t playing;
            {
                pf::LockGuard guard(m_mutex);
                playing = m_playingBuffers.size();
            }
            for (x86::reg32 i = 0; i < samples; ++i)
            {
                const x86::sreg32 raw = m_accumulator[i];
                const x86::sreg32 v = m_dsp.active ? x86::sreg32(m_output[i]) : raw;
                const x86::reg32 magnitude = x86::reg32(v < 0 ? -v : v);
                peak = std::max(peak, magnitude);
                squares += double(v) * double(v);
                fullScale += v >= 32767 || v <= -32768;
                saturated += raw > 32767 || raw < -32768;
            }
            levelFrames += m_grain;
            if (levelFrames >= m_rate * 5)
            {
                pf::logInfo("audio: peak %u rms %.0f full scale %u saturated %u over %u frames, %u buffers playing",
                            peak, std::sqrt(squares / (double(levelFrames) * s_channelCount)), fullScale, saturated,
                            levelFrames, unsigned(playing));
                levelFrames = 0;
                peak = 0;
                squares = 0.0;
                fullScale = 0;
                saturated = 0;
            }
        }
        sceAudioOutOutput(m_port, m_output);
    }
}

AudioBuffer::AudioBuffer(AudioDevice* device, WinApplication* app, x86::reg32 bufferSize, const AudioFormat& format, bool primary)
    :   m_device(device)
    ,   m_bufferSize(bufferSize)
    ,   m_memmap(new MemMap(bufferSize, MemMap::Low, pf::perf::AllocSound))
    ,   m_data(&app->getMemory<x86::reg8>(m_memmap->getBlockStart()))
    ,   m_format(format)
    ,   m_position(0)
    ,   m_staleFrames(0)
    ,   m_phase(0)
    ,   m_frequency(0)
    ,   m_volume(0)
    ,   m_pan(0)
    ,   m_unlockCount(0)
    ,   m_locked(false)
    ,   m_playing(false)
    ,   m_looping(false)
    ,   m_primary(primary)
{
    m_gain[0] = AudioDevice::s_unityGain;
    m_gain[1] = AudioDevice::s_unityGain;
    // A new buffer is zeroed, as on Windows.
    memset(&app->getMemory<x86::reg8>(m_memmap->getBlockStart()), 0, m_bufferSize);
}

AudioBuffer::~AudioBuffer()
{
    m_device->stop(this);
    delete m_memmap;
}

void AudioBuffer::play(bool looping)
{
    m_device->play(this, looping);
}

void AudioBuffer::stop()
{
    m_device->stop(this);
}

bool AudioBuffer::playing() const
{
    pf::LockGuard guard(m_device->mutex());
    return m_playing;
}

x86::reg32 AudioBuffer::lock()
{
    pf::LockGuard guard(m_device->mutex());
    m_locked = true;
    return m_memmap->getBlockStart();
}

void AudioBuffer::unlock()
{
    pf::LockGuard guard(m_device->mutex());
    m_locked = false;
    m_staleFrames = 0;
    if (m_unlockCount < 2)
        ++m_unlockCount;
}

x86::reg32 AudioBuffer::position() const
{
    pf::LockGuard guard(m_device->mutex());
    return m_position;
}

void AudioBuffer::setPosition(x86::reg32 offset)
{
    pf::LockGuard guard(m_device->mutex());
    m_position = offset - offset % m_format.frameBytes();
    m_phase = 0;
}

void AudioBuffer::setFormat(const AudioFormat& format)
{
    pf::LockGuard guard(m_device->mutex());
    m_format = format;
    m_position -= m_position % format.frameBytes();
    m_phase = 0;
    if (m_primary)
        m_device->setOutputRate(format.sampleRate);
}

void AudioBuffer::setVolume(x86::sreg32 volume)
{
    pf::LockGuard guard(m_device->mutex());
    m_volume = volume;
    updateGain();
}

void AudioBuffer::setPan(x86::sreg32 pan)
{
    pf::LockGuard guard(m_device->mutex());
    m_pan = pan;
    updateGain();
}

void AudioBuffer::setFrequency(x86::reg32 frequency)
{
    pf::LockGuard guard(m_device->mutex());
    m_frequency = frequency;
}

// Pan attenuates the opposite channel. The primary buffer's volume and pan apply to the whole mix.
void AudioBuffer::updateGain()
{
    x86::sreg32* gain = m_primary ? m_device->m_masterGain : m_gain;
    gain[0] = attenuationToGain(m_volume - std::max<x86::sreg32>(m_pan, 0));
    gain[1] = attenuationToGain(m_volume + std::min<x86::sreg32>(m_pan, 0));
}

bool AudioBuffer::mixInto(x86::sreg32* accumulator, x86::reg32 frames, x86::reg32 outputRate,
                          const x86::sreg32* masterGain)
{
    // Source frames per output frame, 16.16 fixed point.
    const x86::reg32 step = x86::reg32((x86::reg64(frequency()) << 16) / outputRate);
    const x86::reg32 frameBytes = m_format.frameBytes();
    const x86::reg32 ringFrames = m_bufferSize / frameBytes;
    const x86::reg32 startIndex = m_position / frameBytes;
    x86::reg32 index = startIndex;
    // Frames left before a non-looping buffer ends.
    const x86::reg32 available = m_looping ? ~x86::reg32(0) : ringFrames - index;
    // Streaming ring buffers (write-primary or a looping secondary buffer unlocked repeatedly, such as Carbon's
    // RWAudioCore Dac ~2 s ring) must play silence rather than replaying 2-second-old audio on an underrun.
    const bool streaming = m_primary || (m_looping && m_unlockCount >= 2);
    const bool stale = streaming && m_staleFrames >= ringFrames;
    const x86::sreg32 left = stale ? 0 : (m_gain[0] * masterGain[0]) >> 15;
    const x86::sreg32 right = stale ? 0 : (m_gain[1] * masterGain[1]) >> 15;
    x86::reg32 consumed;
    if (!left && !right)
        consumed = skipFrames(ringFrames, index, available, m_phase, step, frames);
    else if (m_format.bitsPerSample == 16)
    {
        const x86::sreg16* ring = reinterpret_cast<const x86::sreg16*>(m_data);
        if (m_format.channels == 2)
            consumed = mixFrames<x86::sreg16, 2>(ring, ringFrames, index, available, m_phase, step, left, right, accumulator, frames);
        else
            consumed = mixFrames<x86::sreg16, 1>(ring, ringFrames, index, available, m_phase, step, left, right, accumulator, frames);
    }
    else
    {
        if (m_format.channels == 2)
            consumed = mixFrames<x86::reg8, 2>(m_data, ringFrames, index, available, m_phase, step, left, right, accumulator, frames);
        else
            consumed = mixFrames<x86::reg8, 1>(m_data, ringFrames, index, available, m_phase, step, left, right, accumulator, frames);
    }
    // Wipe consumed frames of a streaming ring buffer so even a partial underrun reads silence instead of echoing
    // samples from the previous lap (~2 s earlier). Skip if currently locked to avoid racing an in-flight write.
    if (streaming && !m_locked && consumed > 0)
    {
        const uint8_t silence = m_format.bitsPerSample == 8 ? 0x80u : 0x00u;
        const x86::reg32 clearFrames = std::min(consumed, ringFrames);
        const x86::reg32 firstFrames = std::min(clearFrames, ringFrames - startIndex);
        memset(m_data + startIndex * frameBytes, silence, firstFrames * frameBytes);
        if (clearFrames > firstFrames)
            memset(m_data, silence, (clearFrames - firstFrames) * frameBytes);
    }
    m_staleFrames = std::min(m_staleFrames + consumed, ringFrames);
    m_position = index * frameBytes;
    if (consumed < available)
        return true;
    m_playing = false;
    m_phase = 0;
    return false;
}


}
