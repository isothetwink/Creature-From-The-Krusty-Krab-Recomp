#include "ps2_audio_stream.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

Spu2FrameRing::Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t targetLatencyFrames)
    : m_samples((capacityFrames + 1u) * 2u),
      m_capacity(capacityFrames + 1u),
      m_prebuffer(std::min(prebufferFrames, capacityFrames)),
      m_maxLatency(std::min(maxLatencyFrames, capacityFrames)),
      m_targetLatency(std::min(targetLatencyFrames, capacityFrames))
{
}

size_t Spu2FrameRing::available() const noexcept
{
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    return (write + m_capacity - read) % m_capacity;
}

size_t Spu2FrameRing::push(const int16_t *samples, size_t frames)
{
    const size_t write = m_writeIndex.load(std::memory_order_relaxed);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    const size_t free = m_capacity - 1u - (write + m_capacity - read) % m_capacity;
    const size_t count = std::min(frames, free);
    for (size_t i = 0; i < count;)
    {
        const size_t index = (write + i) % m_capacity;
        const size_t run = std::min(count - i, m_capacity - index);
        std::memcpy(&m_samples[index * 2u], samples + i * 2u, run * 2u * sizeof(int16_t));
        i += run;
    }
    m_writeIndex.store((write + count) % m_capacity, std::memory_order_release);
    return count;
}

size_t Spu2FrameRing::pop(int16_t *out, size_t frames)
{
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    size_t queued = (write + m_capacity - read) % m_capacity;

    if (m_starving && queued < m_prebuffer)
    {
        std::memset(out, 0, frames * 2u * sizeof(int16_t));
        return 0u;
    }
    m_starving = false;

    if (queued > m_maxLatency)
    {
        m_latencyDroppedFrames.fetch_add(queued - m_maxLatency, std::memory_order_relaxed);
        read = (read + queued - m_maxLatency) % m_capacity;
        queued = m_maxLatency;
    }

    // The game produces about 800 stereo frames per guest vertical blank.
    // Time-stretch existing PCM without changing the device sample rate.
    // Only use this path on a streaming ring with sufficient lookahead.
    constexpr size_t reserve = hop + overlap + search;
    if (m_targetLatency >= reserve * 2 && m_prebuffer >= reserve)
    {
        size_t done = 0;
        while (done < frames)
        {
            if (m_position == hop)
            {
                if (queued < reserve)
                    break;
                const double fill = double(queued - reserve) / double(m_targetLatency - reserve);
                const double speed = fill < 0.97 ? std::max(0.025, fill * fill / 0.9409)
                                                 : std::clamp(fill - 0.03, 1.0, 1.10);
                m_rate += (speed - m_rate) * (speed < m_rate ? 0.65 : 0.24);
                // Limit the hop during long gaps to avoid exhausting the queue.
                const double advance = std::max(1.0, std::min(hop * m_rate, (queued - reserve) * 0.4));
                auto sample = [&](size_t index, unsigned ch) {
                    return m_samples[((read + index) % m_capacity) * 2 + ch];
                };
                size_t best = 0;
                if (m_haveTail)
                {
                    // Choose a common alignment for both channels. Subsample
                    // the error metric only. All output samples are retained.
                    double minimum = 1e30;
                    for (size_t offset = 0; offset <= search; ++offset)
                    {
                        double error = 0;
                        for (size_t k = 0; k < overlap; k += 8)
                        {
                            const int l = sample(offset+k,0) - m_tail[k*2];
                            const int r = sample(offset+k,1) - m_tail[k*2+1];
                            error += double(l)*l + double(r)*r;
                            if (error >= minimum) break;
                        }
                        if (error < minimum) { minimum = error; best = offset; }
                        if (!error) break;
                    }
                }
                for (size_t k = 0; k < hop; ++k)
                    for (unsigned c = 0; c < 2; ++c)
                    {
                        const int value = sample(best + k,c);
                        const size_t dst = k*2+c;
                        m_ready[dst] = int16_t(m_haveTail && k < overlap
                            ? (int(k)*value + int(overlap-k)*m_tail[dst])/int(overlap)
                            : value);
                    }
                for(size_t k=0;k<overlap;++k)
                    for(unsigned c=0;c<2;++c)
                        m_tail[2*k+c] = sample(best+hop+k,c);
                m_haveTail = true;
                m_position = 0;
                m_phase += advance;
                const size_t step = size_t(m_phase);
                m_phase -= step;
                read = (read + step) % m_capacity;
                queued -= step;
            }
            const size_t count = std::min(frames-done,hop-m_position);
            std::memcpy(out+2*done,m_ready+2*m_position,count*2*sizeof(int16_t));
            done += count;
            m_position += count;
        }
        m_readIndex.store(read,std::memory_order_release);
        if (done < frames)
        {
            std::memset(out+2*done,0,(frames-done)*2*sizeof(int16_t));
            m_underruns.fetch_add(1u,std::memory_order_relaxed);
            m_haveTail = false;
            m_starving = true;
            m_phase = 0;
        }
        return done;
    }
    double ratio = 1.0;
    if (m_targetLatency)
        ratio += 0.05 * std::clamp(double(queued)/m_targetLatency-1.0,-1.0,1.0);
    size_t produced = 0u;
    double phase = m_phase;
    while (produced < frames)
    {
        const size_t base = static_cast<size_t>(phase);
        const double frac = phase - static_cast<double>(base);
        if (base >= queued || (frac > 0.0 && base + 1u >= queued))
            break;
        const size_t index0 = (read + base) % m_capacity;
        const size_t index1 = (read + base + 1u) % m_capacity;
        for (size_t channel = 0; channel < 2u; ++channel)
        {
            const int16_t s0 = m_samples[index0 * 2u + channel];
            const int16_t s1 = (frac > 0.0) ? m_samples[index1 * 2u + channel] : s0;
            out[produced * 2u + channel] = static_cast<int16_t>(std::lrint(s0 + (s1 - s0) * frac));
        }
        ++produced;
        phase += ratio;
    }
    size_t consumed = static_cast<size_t>(phase);
    if (consumed > queued)
        consumed = queued;
    m_phase = phase - static_cast<double>(consumed);
    m_readIndex.store((read + consumed) % m_capacity, std::memory_order_release);

    if (produced < frames)
    {
        std::memset(out + produced * 2u, 0, (frames - produced) * 2u * sizeof(int16_t));
        m_starving = true;
        m_phase = 0.0;
        m_underruns.fetch_add(1u, std::memory_order_relaxed);
    }
    return produced;
}

namespace
{
    constexpr unsigned int kSpu2SampleRate = 48000u;
    // 250 ms of headroom, 83 ms to (re)start, playback rate held around 100 ms of queue, and never more
    // than 200 ms behind the game. Resampling follows the difference between the emulated clock and the host clock.

    constexpr size_t kRingFrames = kSpu2SampleRate / 4u;
    constexpr size_t kPrebufferFrames = kSpu2SampleRate / 12u;
    constexpr size_t kTargetLatencyFrames = kSpu2SampleRate / 10u;
    constexpr size_t kMaxLatencyFrames = kSpu2SampleRate / 5u;

    // raylib audio callbacks carry no user pointer.
    std::atomic<Spu2FrameRing *> g_activeRing{nullptr};
    std::atomic<bool> g_held{false};

#if !defined(PLATFORM_VITA)
    void fillHostAudio(void *buffer, unsigned int frames)
    {
        // While the game stands still, what is queued waits for it. The sound fades out and in again within
        // 5 ms, so that it does not click.
        constexpr float kFade = 1.0f / (kSpu2SampleRate * 0.005f);
        static float gain = 1.0f;
        const bool held = g_held.load(std::memory_order_acquire);
        int16_t *out = static_cast<int16_t *>(buffer);
        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
        if (!ring || (held && gain <= 0.0f))
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
            return;
        }
        ring->pop(out, frames);
        if (!held && gain >= 1.0f)
            return;
        for (unsigned int i = 0; i < frames; ++i)
        {
            gain = std::clamp(gain + (held ? -kFade : kFade), 0.0f, 1.0f);
            for (unsigned int c = 0; c < 2u; ++c)
                out[i * 2u + c] = static_cast<int16_t>(std::lrint(out[i * 2u + c] * gain));
        }
    }
#endif
}

namespace
{
    std::atomic<uint64_t> g_pushedFrames{0};
}

uint64_t spu2AudioPushedFrames()
{
    return g_pushedFrames.load(std::memory_order_relaxed);
}

void spu2AudioHold(bool held) { g_held.store(held, std::memory_order_release); }

uint64_t spu2AudioUnderruns()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->underruns() : 0u;
}

uint64_t spu2AudioLatencyDroppedFrames()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->latencyDroppedFrames() : 0u;
}

struct Spu2AudioOutput::Impl
{
    Spu2FrameRing ring{kRingFrames, kPrebufferFrames, kMaxLatencyFrames, kTargetLatencyFrames};
    bool started = false;
    bool unavailable = false;
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
#endif

    void start()
    {
#if defined(PLATFORM_VITA)
        unavailable = true;
#else
        // The device is opened with the window; until then audio is dropped, like on a muted TV.
        if (!IsAudioDeviceReady())
            return;
        stream = LoadAudioStream(kSpu2SampleRate, 16u, 2u);
        if (!IsAudioStreamValid(stream))
        {
            unavailable = true;
            return;
        }
        g_activeRing.store(&ring, std::memory_order_release);
        SetAudioStreamCallback(stream, &fillHostAudio);
        PlayAudioStream(stream);
        started = true;
#endif
    }

    ~Impl()
    {
#if !defined(PLATFORM_VITA)
        if (started)
        {
            StopAudioStream(stream);
            g_activeRing.store(nullptr, std::memory_order_release);
            UnloadAudioStream(stream);
        }
#endif
    }
};

Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())
{
}

Spu2AudioOutput::~Spu2AudioOutput() = default;

namespace
{
    // PS2X_AUDIO_CAPTURE=<file.wav> records the SPU2 mix as the runtime produces it, independent
    // of the host device, so audio regressions can be compared offline.
    class Spu2WavCapture
    {
    public:
        Spu2WavCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_CAPTURE");
            if (!path || !*path)
                return;
            m_file = std::fopen(path, "wb");
            if (!m_file)
            {
                std::fprintf(stderr, "[audio] PS2X_AUDIO_CAPTURE: cannot open '%s' for writing\n", path);
                return;
            }
            writeHeader();
        }

        ~Spu2WavCapture()
        {
            if (m_file)
                std::fclose(m_file);
        }

        void append(const int16_t *samples, size_t frames)
        {
            if (!m_file || frames == 0u)
                return;
            std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
            m_dataBytes += static_cast<uint32_t>(frames * sizeof(int16_t) * 2u);
            // Keep the header valid so a killed process still leaves a playable file.
            writeHeader();
            std::fseek(m_file, 0, SEEK_END);
        }

    private:
        static void put32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v);
            p[1] = static_cast<uint8_t>(v >> 8u);
            p[2] = static_cast<uint8_t>(v >> 16u);
            p[3] = static_cast<uint8_t>(v >> 24u);
        }

        void writeHeader()
        {
            uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                             16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
                             'd', 'a', 't', 'a', 0, 0, 0, 0};
            put32(h + 4, 36u + m_dataBytes);
            put32(h + 24, kSpu2SampleRate);
            put32(h + 28, kSpu2SampleRate * 4u);
            put32(h + 40, m_dataBytes);
            std::fseek(m_file, 0, SEEK_SET);
            std::fwrite(h, 1, sizeof(h), m_file);
        }

        std::FILE *m_file = nullptr;
        uint32_t m_dataBytes = 0u;
    };
}

void Spu2AudioOutput::submit(const int16_t *samples, size_t frames)
{
    static Spu2WavCapture capture;
    capture.append(samples, frames);
    if (!m_impl->started && !m_impl->unavailable)
        m_impl->start();
    if (m_impl->started)
    {
        g_pushedFrames.fetch_add(frames, std::memory_order_relaxed);
        if (!g_held.load(std::memory_order_acquire))
            m_impl->ring.push(samples, frames);
    }
}


