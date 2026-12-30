// Linux ALSA/PipeWire audio server for PocketNT (replacement for Android AAudio pntsound).
// Connects to the session's sound shared memory on fd 3, mixes playback streams, and records microphone.
#include <alsa/asoundlib.h>
#include <errno.h>
#include <linux/futex.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <thread>

#include "../driver/common/sound.hpp"

namespace {

using namespace sound;

Shared* g_shared = nullptr;

long futex(std::atomic<uint32_t>& w, int op, uint32_t val, const timespec* ts = nullptr) {
    return syscall(SYS_futex, reinterpret_cast<uint32_t*>(&w), op, val, ts, nullptr, 0);
}

void ticked() {
    g_shared->tick.fetch_add(1);
    futex(g_shared->tick, FUTEX_WAKE, 0x7FFFFFFF);
}

float value(const std::atomic<uint32_t>& bits) {
    return std::bit_cast<float>(bits.load(std::memory_order_relaxed));
}

void mix(Frame* out, uint32_t n) {
    memset(out, 0, n * sizeof(Frame));
    for (uint32_t i = 0; i < kStreams; ++i) {
        Stream& s = g_shared->streams[i];
        if (!s.pid || !s.running || s.recording) continue;
        uint64_t at = s.read, there = s.written;
        uint32_t k = there > at ? static_cast<uint32_t>(std::min<uint64_t>(n, there - at)) : 0;
        const Frame* ring = sound::ring(g_shared, i);
        float left = value(s.gain[0]), right = value(s.gain[1]), peak[2] = {};
        for (uint32_t j = 0; j < k; ++j) {
            const Frame& f = ring[(at + j) % kRingFrames];
            peak[0] = std::max(peak[0], fabsf(f.left));
            peak[1] = std::max(peak[1], fabsf(f.right));
            out[j].left += f.left * left;
            out[j].right += f.right * right;
        }
        for (int c = 0; c < 2; ++c) s.peak[c] = std::bit_cast<uint32_t>(peak[c]);
        s.read.compare_exchange_strong(at, at + k);
    }
    float gain = g_shared->mute ? 0 : value(g_shared->gain), peak[2] = {};
    for (uint32_t j = 0; j < n; ++j) {
        out[j].left = std::clamp(out[j].left * gain, -1.0f, 1.0f);
        out[j].right = std::clamp(out[j].right * gain, -1.0f, 1.0f);
        peak[0] = std::max(peak[0], fabsf(out[j].left));
        peak[1] = std::max(peak[1], fabsf(out[j].right));
    }
    for (int c = 0; c < 2; ++c) g_shared->peak[c] = std::bit_cast<uint32_t>(peak[c]);
}

void record(const float* mono, uint32_t n) {
    for (uint32_t i = 0; i < kStreams; ++i) {
        Stream& s = g_shared->streams[i];
        if (!s.pid || !s.running || !s.recording) continue;
        uint64_t at = s.written;
        Frame* ring = sound::ring(g_shared, i);
        float gain = value(s.gain[0]), peak = 0;
        uint32_t k = static_cast<uint32_t>(std::min<uint64_t>(n, kRingFrames - std::min<uint64_t>(at - s.read, kRingFrames)));
        for (uint32_t j = 0; j < k; ++j) {
            float v = mono ? mono[j] * gain : 0;
            peak = std::max(peak, fabsf(v));
            ring[(at + j) % kRingFrames] = {v, v};
        }
        for (int c = 0; c < 2; ++c) s.peak[c] = std::bit_cast<uint32_t>(peak);
        s.written = at + k;
    }
}

uint64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

snd_pcm_t* open_alsa(bool capture) {
    snd_pcm_t* pcm = nullptr;
    if (snd_pcm_open(&pcm, "default", capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK, 0) < 0)
        return nullptr;
    if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_FLOAT_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                           capture ? 1 : 2, kRate, 1, 40000) < 0) {
        snd_pcm_close(pcm);
        return nullptr;
    }
    return pcm;
}

struct Worker {
    std::atomic<bool> stop{false};
    std::thread th;
    bool capture = false;

    bool active() const { return th.joinable(); }
    void start(bool cap) {
        if (th.joinable()) return;
        capture = cap;
        stop = false;
        th = std::thread([this] {
            snd_pcm_t* pcm = open_alsa(capture);
            if (!pcm) return;
            if (!capture) g_shared->latency = kPeriod * 2;
            Frame out_buf[kPeriod];
            float in_buf[kPeriod];
            while (!stop.load(std::memory_order_relaxed)) {
                if (!capture) {
                    mix(out_buf, kPeriod);
                    snd_pcm_sframes_t r = snd_pcm_writei(pcm, out_buf, kPeriod);
                    if (r < 0) snd_pcm_recover(pcm, static_cast<int>(r), 1);
                } else {
                    snd_pcm_sframes_t r = snd_pcm_readi(pcm, in_buf, kPeriod);
                    if (r < 0) {
                        snd_pcm_recover(pcm, static_cast<int>(r), 1);
                        memset(in_buf, 0, sizeof(in_buf));
                    }
                    record(in_buf, kPeriod);
                }
                ticked();
            }
            snd_pcm_close(pcm);
        });
    }
    void close() {
        if (!th.joinable()) return;
        stop = true;
        th.join();
    }
};

}  // namespace

int main() {
    void* p = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_SHARED, 3, 0);
    if (p == MAP_FAILED) return 1;
    g_shared = static_cast<Shared*>(p);
    signal(SIGPIPE, SIG_IGN);
    g_shared->latency = 0;
    g_shared->wanted = 0;
    g_shared->alive = 1;

    Worker out, in;
    uint64_t last_out = now_ns(), last_in = 0, last_look = 0;
    for (;;) {
        uint32_t seen = g_shared->wake;
        uint64_t now = now_ns();
        bool plays = false, records = false;
        for (Stream& s : g_shared->streams) {
            uint32_t pid = s.pid;
            if (!pid) continue;
            if (now - last_look > 1000000000ull && kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
                s.running = 0;
                s.pid.compare_exchange_strong(pid, 0);
                continue;
            }
            if (s.running) (s.recording ? records : plays) = true;
        }
        if (now - last_look > 1000000000ull) last_look = now;
        if (plays) last_out = now;
        if (records) last_in = now;

        if (out.active() && now - last_out > 3000000000ull) out.close();
        if (in.active() && now - last_in > 3000000000ull) in.close();
        if (plays && !out.active()) out.start(false);
        if (records && !in.active()) in.start(true);

        if (!plays && !records && now - std::max(last_out, last_in) > 10000000000ull) {
            out.close();
            in.close();
            g_shared->alive = 0;
            bool runs = false;
            for (Stream& s : g_shared->streams) runs |= s.pid && s.running;
            if (!runs) return 0;
            g_shared->alive = 1;
        }
        timespec ts{0, 250000000};
        futex(g_shared->wake, FUTEX_WAIT, seen, &ts);
    }
}
