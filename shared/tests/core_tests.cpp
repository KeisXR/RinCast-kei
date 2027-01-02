// Loopback tests for the transport: handshake key agreement, reliable control
// messages under loss, video FEC recovery and discovery parsing.
#include <atomic>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <random>
#include <thread>
#include <limits>

#include "rc/audio_codec.h"
#include "rc/battery.h"
#include "rc/connection.h"
#include "rc/controller_tracking.h"
#include "rc/discovery.h"
#include "rc/hand_skeleton.h"
#include "rc/handshake.h"
#include "rc/mic_dsp.h"
#include "rc/motion_field.h"
#include "rc/music.h"
#include "rc/platform.h"
#include "rc/video_transport.h"
#include "opus.h"
#ifdef RC_TEST_RNNOISE
#include "rnnoise.h"
#endif

using namespace rc;

static int g_failures = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                              \
        }                                                              \
    } while (0)

struct Peer {
    UdpSocket socket;
    std::unique_ptr<Connection> conn;
    std::thread thread;
    std::atomic<bool> stop{false};
    double dropRate = 0;
    std::mt19937 rng{1234};

    void Run() {
        thread = std::thread([this] {
            uint8_t buf[2048];
            NetAddress from;
            std::uniform_real_distribution<double> dist(0, 1);
            while (!stop) {
                const int n = socket.RecvFrom(buf, sizeof(buf), from, 5);
                if (n > 0) {
                    if (dist(rng) < dropRate) continue;
                    conn->HandleDatagram(buf, size_t(n), from);
                }
                conn->Tick(NowNs());
            }
        });
    }
    void Stop() {
        stop = true;
        if (thread.joinable()) thread.join();
    }
};

static void TestHandshakeAndTransport() {
    auto client = crypto::KeyPair::Generate();
    auto server = crypto::KeyPair::Generate();
    const std::string ctx = SessionContext("cn", "sn", "secret");
    auto ck = crypto::DeriveSessionKeys(client.secretKey, server.publicKey, client.publicKey, server.publicKey, ctx);
    auto sk = crypto::DeriveSessionKeys(server.secretKey, client.publicKey, client.publicKey, server.publicKey, ctx);
    CHECK(ck.clientToServer == sk.clientToServer);
    CHECK(ck.serverToClient == sk.serverToClient);

    HandshakePacket hello;
    hello.type = PacketType::Hello;
    hello.publicKey = client.publicKey;
    hello.json = R"({"deviceId":"x"})";
    auto bytes = BuildHandshake(hello);
    HandshakePacket parsed;
    CHECK(IsHandshakeDatagram(bytes.data(), bytes.size()));
    CHECK(ParseHandshake(bytes.data(), bytes.size(), parsed));
    CHECK(parsed.publicKey == client.publicKey && parsed.json == hello.json);
    CHECK(HelloProof("s", client.publicKey) == HelloProof("s", client.publicKey));
    CHECK(HelloProof("s", client.publicKey) != HelloProof("t", client.publicKey));

    Peer a, b;
    CHECK(a.socket.Open(0));
    CHECK(b.socket.Open(0));
    NetAddress aAddr{0x7F000001, a.socket.LocalPort()};
    NetAddress bAddr{0x7F000001, b.socket.LocalPort()};
    a.conn = std::make_unique<Connection>(&a.socket, bAddr, 42, sk, true, kMaxDatagramLan);
    b.conn = std::make_unique<Connection>(&b.socket, aAddr, 42, ck, false, kMaxDatagramLan);
    a.dropRate = 0.2;
    b.dropRate = 0.2;

    std::atomic<int> received{0};
    std::string big(100000, 'x');
    for (size_t i = 0; i < big.size(); i++) big[i] = char('a' + i % 26);
    std::atomic<bool> bigOk{false};
    std::atomic<int> order{0};
    b.conn->SetControlHandler([&](const std::string& m) {
        if (m.size() == big.size()) {
            bigOk = (m == big);
        } else {
            const int idx = std::atoi(m.c_str());
            if (idx != order.load()) std::printf("out of order %d vs %d\n", idx, order.load());
            order = idx + 1;
        }
        received++;
    });

    // Video: frames with FEC through a lossy link.
    std::atomic<int> framesOk{0};
    VideoReassembler reasm([&](ReceivedFrame&& f) {
        bool ok = f.bitstream.size() == 50000 + f.frameIndex;
        for (size_t i = 0; ok && i < f.bitstream.size(); i++) ok = f.bitstream[i] == uint8_t(i * 7 + f.frameIndex);
        if (ok) framesOk++;
    });
    b.conn->SetPacketHandler([&](PacketType t, const uint8_t* p, size_t n) {
        if (t == PacketType::Video) reasm.HandleFragment(p, n);
        if (t == PacketType::VideoParity) reasm.HandleParity(p, n);
    });

    a.Run();
    b.Run();
    for (int i = 0; i < 200; i++) a.conn->SendControl(std::to_string(i));
    a.conn->SendControl(big);

    const int64_t start = NowNs();
    while (received < 201 && NowNs() - start < 10'000'000'000LL) SleepMs(10);
    CHECK(received == 201);
    CHECK(bigOk);
    CHECK(order == 200);

    // Low loss for video to make FEC meaningful (single loss per group recoverable).
    b.dropRate = 0.01;
    a.dropRate = 0;
    SleepMs(200);
    VideoPacketizer pkt(a.conn.get());
    pkt.SetFecPercent(10);
    for (uint32_t f = 1; f <= 60; f++) {
        std::vector<uint8_t> data(50000 + f);
        for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t(i * 7 + f);
        DesktopFrameMetadata meta{};
        pkt.SendFrame(1, VideoCodec::HEVC, 0, f, &meta, sizeof(meta), data.data(), data.size());
        SleepMs(5);
    }
    SleepMs(300);
    auto stats = reasm.TakeStats();
    std::printf("video: %d/60 frames ok, %u recovered, %u lost frags, rtt %.2fms, offset %lldns\n", framesOk.load(),
                stats.fragmentsRecovered, stats.fragmentsLost, b.conn->Stats().rttMs,
                (long long)b.conn->ClockOffsetNs());
    CHECK(framesOk >= 50);
    CHECK(std::llabs(b.conn->ClockOffsetNs()) < 2'000'000);  // same machine => ~0

    a.Stop();
    b.Stop();
}

static void TestIdentity() {
    const auto seed = crypto::NewIdentitySeed();
    const auto id = crypto::IdentityPublicKey(seed);
    const auto eph = crypto::KeyPair::Generate();
    const auto sig = crypto::SignConnection(seed, eph.publicKey, "nonce");
    CHECK(crypto::VerifyConnection(id, eph.publicKey, "nonce", sig));
    CHECK(!crypto::VerifyConnection(id, eph.publicKey, "other", sig));
    CHECK(!crypto::VerifyConnection(id, crypto::KeyPair::Generate().publicKey, "nonce", sig));  // a replay can't reuse it
    CHECK(!crypto::VerifyConnection(crypto::IdentityPublicKey(crypto::NewIdentitySeed()), eph.publicKey, "nonce", sig));
}

static void TestDiscovery() {
    DiscoveryAnnounce a;
    a.serverId = "abc";
    a.name = "Gaming PC";
    a.accountLinked = true;
    a.nonce = 7;
    auto bytes = BuildAnnounce(a);
    DiscoveryAnnounce b;
    CHECK(ParseAnnounce(bytes.data(), bytes.size(), b));
    CHECK(b.serverId == "abc" && b.name == "Gaming PC" && b.accountLinked && b.nonce == 7);
    DiscoveryProbe p;
    CHECK(!ParseProbe(bytes.data(), bytes.size(), p));
}

static void TestAudio() {
    AudioEncoder enc;
    AudioDecoder dec;
    CHECK(enc.Init(48000, 2, 128000, true));
    CHECK(dec.Init(48000, 2));
    std::vector<int16_t> pcm(480 * 2);
    for (int i = 0; i < 480; i++) pcm[i * 2] = pcm[i * 2 + 1] = int16_t(8000 * std::sin(i * 0.05));
    uint8_t packet[1500];
    const int n = enc.Encode(pcm.data(), 480, packet, sizeof(packet));
    CHECK(n > 0);
    std::vector<int16_t> out(5760 * 2);
    CHECK(dec.Decode(packet, n, out.data(), 5760) == 480);

    JitterBuffer jb;
    jb.Configure(2, 48000, 20, 100);
    for (int i = 0; i < 3; i++) jb.Push(pcm.data(), 480);
    std::vector<int16_t> o(480 * 2);
    CHECK(jb.Pop(o.data(), 480) == 480);
    // Running dry after playback started means the network was late: hold 20 ms more.
    CHECK(jb.TargetMs() == 20);
    for (int i = 0; i < 3; i++) jb.Pop(o.data(), 480);
    CHECK(jb.TargetMs() == 40);
    CHECK(jb.Pop(o.data(), 480) == 0);  // priming again, to the new target
}

static void TestAudioEncoderConfig() {
    // Low-delay voice (CELT): 96 kbps, max complexity, no FEC/loss hint.
    {
        AudioEncoderConfig cfg;
        cfg.channels = 1;
        cfg.bitrate = 96000;
        cfg.lowDelay = true;
        cfg.voice = true;
        cfg.complexity = 10;
        cfg.packetLossPerc = 0;
        cfg.inbandFec = true;  // ignored for low delay
        AudioEncoder enc;
        CHECK(enc.Init(cfg));
        CHECK(enc.Init(cfg));  // re-init releases the previous encoder
        CHECK(enc.Channels() == 1);
        AudioDecoder dec;
        CHECK(dec.Init(48000, 1));
        int16_t pcm[480];
        int16_t out[5760];
        uint8_t packet[1500];
        for (int k = 0; k < 20; k++) {
            for (int i = 0; i < 480; i++) pcm[i] = int16_t(6000 * std::sin(6.2831853 * 220.0 * (k * 480 + i) / 48000));
            const int n = enc.Encode(pcm, 480, packet, sizeof(packet));
            CHECK(n > 0);
            CHECK(!opus_packet_has_lbrr(packet, n));
            CHECK(dec.Decode(packet, n, out, 5760) == 480);
        }
    }
    // VoIP (SILK/hybrid) with in-band FEC: a lost frame is recovered from the next packet.
    {
        AudioEncoderConfig cfg;
        cfg.channels = 1;
        cfg.bitrate = 32000;
        cfg.lowDelay = false;
        cfg.voice = true;
        cfg.complexity = 10;
        cfg.inbandFec = true;
        cfg.packetLossPerc = 10;
        AudioEncoder enc;
        CHECK(enc.Init(cfg));
        AudioDecoder dec;
        CHECK(dec.Init(48000, 1));
        int16_t pcm[960];
        int16_t out[5760];
        std::vector<std::vector<uint8_t>> packets;
        bool anyLbrr = false;
        std::mt19937 rng(7);
        std::normal_distribution<double> noise(0, 300);
        for (int k = 0; k < 50; k++) {
            for (int i = 0; i < 960; i++) {
                const double t = (k * 960 + i) / 48000.0;
                // Voiced-ish: harmonics of 150 Hz plus breath noise.
                pcm[i] = int16_t(3000 * std::sin(6.2831853 * 150 * t) + 1500 * std::sin(6.2831853 * 300 * t) +
                                 800 * std::sin(6.2831853 * 450 * t) + noise(rng));
            }
            uint8_t buf[1500];
            const int n = enc.Encode(pcm, 960, buf, sizeof(buf));
            CHECK(n > 0);
            if (n > 0) {
                packets.emplace_back(buf, buf + n);
                if (k > 2 && opus_packet_has_lbrr(buf, n)) anyLbrr = true;
            }
        }
        CHECK(anyLbrr);
        for (size_t k = 0; k < packets.size(); k++) {
            if (k == 30) {  // lost: conceal it from packet 31's FEC
                CHECK(dec.DecodeFec(packets[k + 1].data(), int(packets[k + 1].size()), out, 960) == 960);
                continue;
            }
            CHECK(dec.Decode(packets[k].data(), int(packets[k].size()), out, 5760) == 960);
        }
    }
    // Legacy Init still works for both modes.
    AudioEncoder legacy;
    CHECK(legacy.Init(48000, 2, 128000, true));
    CHECK(legacy.Init(48000, 1, 64000, false));
}

// Largest |x[i] - x[i-1]| over one channel of interleaved audio.
static int MaxJump(const std::vector<int16_t>& x, int channels, int ch = 0, size_t from = 0) {
    int worst = 0;
    for (size_t i = from + 1; i * channels + ch < x.size(); i++)
        worst = std::max(worst, std::abs(int(x[i * channels + ch]) - int(x[(i - 1) * channels + ch])));
    return worst;
}

static void TestJitterBufferSmooth() {
    constexpr double kHz = 440, kAmp = 8000;
    const int slope = int(kAmp * 6.2831853 * kHz / 48000) + 1;  // natural max step of the sine: ~461
    // Bit-exact passthrough while the fill level stays near target.
    {
        JitterBuffer jb;
        jb.Configure(2, 48000, 20, 100);
        std::vector<int16_t> in, out;
        int64_t t = 0;
        auto push = [&](int frames) {
            std::vector<int16_t> b(size_t(frames) * 2);
            for (int i = 0; i < frames; i++, t++) {
                const int16_t s = int16_t(std::lround(kAmp * std::sin(6.2831853 * kHz * double(t) / 48000)));
                b[2 * i] = s;
                b[2 * i + 1] = int16_t(-s);
                in.push_back(s);
            }
            jb.Push(b.data(), frames);
        };
        push(480);
        push(480);
        std::vector<int16_t> o(480 * 2);
        for (int k = 0; k < 50; k++) {
            CHECK(jb.Pop(o.data(), 480) == 480);
            for (int i = 0; i < 480; i++) {
                out.push_back(o[2 * i]);
                CHECK(o[2 * i + 1] == int16_t(-o[2 * i]) || o[2 * i] == -32768);
            }
            push(480);
        }
        bool exact = true;
        for (size_t i = 64; i < out.size(); i++) exact &= out[i] == in[i];
        CHECK(exact);
        // The start fades in instead of jumping straight to full level.
        CHECK(std::abs(out[0]) <= int(kAmp / 32));
    }
    // Producer 0.4% fast, then 0.4% slow: the fractional resampler absorbs it with no
    // skipped/repeated samples, so the 440 Hz sine never jumps more than its own slope.
    {
        JitterBuffer jb;
        jb.Configure(1, 48000, 40, 200);
        const int target = 1920;
        int64_t t = 0;
        auto push = [&](int frames) {
            std::vector<int16_t> b(static_cast<size_t>(frames));
            for (int i = 0; i < frames; i++, t++)
                b[i] = int16_t(std::lround(kAmp * std::sin(6.2831853 * kHz * double(t) / 48000)));
            jb.Push(b.data(), frames);
        };
        for (int k = 0; k < 4; k++) push(480);
        std::vector<int16_t> out;
        std::vector<int16_t> o(480);
        int realTotal = 0, pops = 0;
        int maxFill = 0, minFill = 1 << 30;
        for (int k = 0; k < 3000; k++) {
            realTotal += jb.Pop(o.data(), 480);
            pops++;
            out.insert(out.end(), o.begin(), o.end());
            push(482);
            if (k > 500) maxFill = std::max(maxFill, jb.BufferedFrames());
        }
        CHECK(realTotal == pops * 480);                  // never ran dry
        CHECK(maxFill < target * 7 / 4);                 // drift was corrected, no overflow drop
        CHECK(maxFill > target * 5 / 4);                 // ...by the resampler above the deadband
        for (int k = 0; k < 6000; k++) {
            realTotal += jb.Pop(o.data(), 480);
            pops++;
            out.insert(out.end(), o.begin(), o.end());
            push(478);
            if (k > 3000) minFill = std::min(minFill, jb.BufferedFrames());
        }
        CHECK(realTotal == pops * 480);
        CHECK(minFill > target / 4);
        CHECK(minFill < target * 3 / 4);
        CHECK(jb.TargetMs() == 40);
        // Resampling at up to +0.5% steepens the sine by that much, plus int16 rounding.
        // Dropping or repeating a sample (the old approach) gives up to ~2x slope.
        const int jump = MaxJump(out, 1, 0, 64);
        CHECK(jump <= slope * 1.006 + 2);
        if (jump > slope * 1.006 + 2) std::printf("  jitter drift max jump %d (slope %d)\n", jump, slope);
    }
    // Underrun fades out, resume fades in, and an overflow drop crossfades the splice.
    {
        JitterBuffer jb;
        jb.Configure(1, 48000, 20, 100);
        int64_t t = 0;
        auto push = [&](int frames) {
            std::vector<int16_t> b(static_cast<size_t>(frames));
            for (int i = 0; i < frames; i++, t++)
                b[i] = int16_t(std::lround(kAmp * std::sin(6.2831853 * kHz * double(t) / 48000)));
            jb.Push(b.data(), frames);
        };
        std::vector<int16_t> out, o(480);
        auto pop = [&](int frames) {
            o.resize(size_t(frames));
            const int real = jb.Pop(o.data(), frames);
            out.insert(out.end(), o.begin(), o.end());
            return real;
        };
        push(960);
        for (int k = 0; k < 3; k++) pop(480);  // runs dry inside the 3rd pop
        // The tail decays to silence within 64 frames of the underrun, then stays silent.
        size_t lastNonZero = 0;
        for (size_t i = 0; i < out.size(); i++)
            if (out[i] != 0) lastNonZero = i;
        CHECK(lastNonZero < 961 + 64);
        CHECK(lastNonZero > 900);
        const int fadeStep = int(kAmp / 64) + 4;  // a 64-frame gain ramp adds at most amp/64 per step
        CHECK(MaxJump(out, 1) <= slope + fadeStep);
        CHECK(jb.TargetMs() == 40);
        // Resume: fade in from zero.
        const size_t resumeAt = out.size();
        push(1920);
        CHECK(pop(480) == 480);
        CHECK(std::abs(out[resumeAt]) <= int(kAmp / 32));
        CHECK(MaxJump(out, 1, 0, resumeAt - 1) <= slope + fadeStep);
        // Overflow: max is 100 ms = 4800 frames. The 8th push crosses it and drops the
        // oldest audio back to the 40 ms target, splicing mid-buffer.
        const size_t spliceAt = out.size();
        for (int k = 0; k < 8; k++) push(480);
        CHECK(jb.BufferedFrames() == 1920);
        for (int k = 0; k < 4; k++) CHECK(pop(480) == 480);
        // Two phases of one sine blended over 64 frames: at most slope + 2*amp/65 per step,
        // far from the ~2*amp a hard splice can produce.
        CHECK(MaxJump(out, 1, 0, spliceAt - 1) <= slope + int(2 * kAmp / 65) + 4);
    }
}

// Amplitude of a `hz` tone in x[from..] and the RMS of what is left after removing it.
static void FitTone(const std::vector<int16_t>& x, double rate, double hz, size_t from, double& amp, double& residual) {
    double sc = 0, cc = 0, ss = 0, sx = 0, cx = 0;
    for (size_t i = from; i < x.size(); i++) {
        const double s = std::sin(6.283185307179586 * hz * double(i) / rate), c = std::cos(6.283185307179586 * hz * double(i) / rate);
        ss += s * s;
        cc += c * c;
        sc += s * c;
        sx += s * x[i];
        cx += c * x[i];
    }
    const double det = ss * cc - sc * sc;
    const double a = (sx * cc - cx * sc) / det, b = (cx * ss - sx * sc) / det;
    amp = std::sqrt(a * a + b * b);
    double r = 0;
    for (size_t i = from; i < x.size(); i++) {
        const double e = x[i] - a * std::sin(6.283185307179586 * hz * double(i) / rate) - b * std::cos(6.283185307179586 * hz * double(i) / rate);
        r += e * e;
    }
    residual = std::sqrt(r / double(x.size() - from));
}

static void TestMicPreprocessor() {
    // DC offset is removed by the 80 Hz high-pass.
    {
        MicPreprocessor mp;
        mp.Reset(48000);
        std::vector<int16_t> x(48000, 5000);
        mp.Process(x.data(), int(x.size()), 1.0f);
        int worst = 0;
        for (size_t i = 43200; i < x.size(); i++) worst = std::max(worst, std::abs(int(x[i])));
        CHECK(worst < 20);
    }
    // 1 kHz passes at unity; 30 Hz rumble is cut.
    for (double hz : {1000.0, 30.0}) {
        MicPreprocessor mp;
        mp.Reset(48000);
        std::vector<int16_t> x(48000);
        for (size_t i = 0; i < x.size(); i++) x[i] = int16_t(std::lround(10000 * std::sin(6.283185307179586 * hz * double(i) / 48000)));
        mp.Process(x.data(), int(x.size()), 1.0f);
        double amp, residual;
        FitTone(x, 48000, hz, 24000, amp, residual);
        if (hz == 1000.0) {
            CHECK(amp > 9800 && amp < 10200);
            CHECK(residual < 50);
        } else {
            CHECK(amp < 1500);  // 2nd order at 80 Hz: ~-17 dB at 30 Hz
        }
    }
    // Gain changes glide (~10 ms) instead of stepping.
    {
        MicPreprocessor mp;
        mp.Reset(48000);
        std::vector<int16_t> x(48000);
        for (size_t i = 0; i < x.size(); i++) x[i] = int16_t(std::lround(10000 * std::sin(6.283185307179586 * 1000 * double(i) / 48000)));
        mp.Process(x.data(), 24000, 1.0f);
        mp.Process(x.data() + 24000, 24000, 0.0f);  // mute
        CHECK(MaxJump(x, 1, 0, 1000) <= 1320);       // never steeper than the tone itself (~1309)
        int early = 0, late = 0;
        for (size_t i = 24000; i < 24048; i++) early = std::max(early, std::abs(int(x[i])));
        for (size_t i = 24000 + 4800; i < x.size(); i++) late = std::max(late, std::abs(int(x[i])));
        CHECK(early > 5000);  // still audible 1 ms after the mute: no click
        CHECK(late < 10);     // gone after 100 ms
        CHECK(mp.CurrentGain() < 1e-3);
    }
    // A 2x hot signal is soft-limited below full scale instead of clipping or wrapping.
    {
        MicPreprocessor mp;
        mp.Reset(48000);
        std::vector<int16_t> x(48000);
        for (size_t i = 0; i < x.size(); i++) x[i] = int16_t(std::lround(30000 * std::sin(6.283185307179586 * 500 * double(i) / 48000)));
        mp.Process(x.data(), int(x.size()), 2.0f);
        int peak = 0;
        for (size_t i = 4800; i < x.size(); i++) peak = std::max(peak, std::abs(int(x[i])));
        CHECK(peak > int(0.9 * 32768));
        CHECK(peak <= int(0.995 * 32768) + 1);
        CHECK(MaxJump(x, 1, 0, 4800) < 6000);  // no wrap-around (+/-65535 steps)
        // Monotonic transfer: the limiter preserves sign and order.
        CHECK(MicPreprocessor::SoftLimit(0.5) == 0.5);
        CHECK(MicPreprocessor::SoftLimit(2.0) > MicPreprocessor::SoftLimit(1.0));
        CHECK(MicPreprocessor::SoftLimit(-2.0) == -MicPreprocessor::SoftLimit(2.0));
        CHECK(MicPreprocessor::SoftLimit(100.0) <= 0.995);
    }
}

static void TestMicResampler() {
    // 16 kHz mono int16 -> 48 kHz.
    {
        MicResampler rs;
        rs.Configure(16000, 1, false, 48000);
        std::vector<int16_t> in(16000), out;
        for (size_t i = 0; i < in.size(); i++) in[i] = int16_t(std::lround(16000 * std::sin(6.283185307179586 * 1000 * double(i) / 16000)));
        for (size_t i = 0; i < in.size(); i += 160) rs.Process(in.data() + i, 160, out);  // 10 ms chunks
        CHECK(std::abs(int(out.size()) - 48000) <= 6);
        double amp, residual;
        FitTone(out, 48000, 1000, 4800, amp, residual);
        CHECK(amp > 15200 && amp < 16400);
        CHECK(residual < 300);
    }
    // 44.1 kHz stereo float -> 48 kHz mono.
    {
        MicResampler rs;
        rs.Configure(44100, 2, true, 48000);
        std::vector<float> in(44100 * 2);
        for (size_t i = 0; i < 44100; i++) in[2 * i] = in[2 * i + 1] = float(0.5 * std::sin(6.283185307179586 * 1000 * double(i) / 44100));
        std::vector<int16_t> out;
        for (size_t i = 0; i < 44100; i += 441) rs.Process(in.data() + i * 2, 441, out);
        CHECK(std::abs(int(out.size()) - 48000) <= 6);
        double amp, residual;
        FitTone(out, 48000, 1000, 4800, amp, residual);
        CHECK(amp > 0.95 * 16384 && amp < 1.03 * 16384);
        CHECK(residual < 300);
    }
    // 48 kHz -> 16 kHz: a 15 kHz tone (above the new Nyquist) is attenuated, not aliased at full level.
    {
        MicResampler rs;
        rs.Configure(48000, 1, false, 16000);
        std::vector<int16_t> in(48000), out;
        for (size_t i = 0; i < in.size(); i++) in[i] = int16_t(std::lround(16000 * std::sin(6.283185307179586 * 15000 * double(i) / 48000)));
        rs.Process(in.data(), int(in.size()), out);
        CHECK(std::abs(int(out.size()) - 16000) <= 4);
        double rms = 0;
        for (size_t i = 1600; i < out.size(); i++) rms += double(out[i]) * out[i];
        rms = std::sqrt(rms / double(out.size() - 1600));
        CHECK(rms < 0.25 * 16000 / std::sqrt(2.0));
    }
    // Same rate, mono int16: bit-exact passthrough.
    {
        MicResampler rs;
        rs.Configure(48000, 1, false, 48000);
        const int16_t in[5] = {1, -2, 3, 32767, -32768};
        std::vector<int16_t> out;
        rs.Process(in, 5, out);
        CHECK(out.size() == 5 && std::memcmp(out.data(), in, sizeof(in)) == 0);
    }
}

static void TestSpscRing() {
    SpscRing<int> ring(6);  // rounds up to 8
    CHECK(ring.Capacity() == 8);
    int buf[16];
    int next = 0, expect = 0;
    auto write = [&](int n) {
        int src[16];
        for (int i = 0; i < n; i++) src[i] = next++;
        return ring.Write(src, size_t(n));
    };
    CHECK(write(5) == 5);
    CHECK(ring.Read(buf, 3) == 3);
    for (int i = 0; i < 3; i++) CHECK(buf[i] == expect++);
    CHECK(write(5) == 5);  // wraps around the end
    CHECK(ring.Available() == 7);
    CHECK(ring.Read(buf, 16) == 7);
    bool ok = true;
    for (int i = 0; i < 7; i++) ok &= buf[i] == expect++;
    CHECK(ok);
    CHECK(ring.Dropped() == 0);
    // Overflow: only what fits is written; the rest is counted.
    CHECK(write(10) == 8);
    CHECK(ring.Dropped() == 2);
    CHECK(ring.Read(buf, 16) == 8);
    ok = true;
    for (int i = 0; i < 8; i++) ok &= buf[i] == expect++;
    CHECK(ok);
    ring.Clear();
    CHECK(ring.Available() == 0 && ring.Dropped() == 0);

    // Two threads: values arrive strictly increasing; read + dropped == written.
    SpscRing<int> r2(1024);
    constexpr int kTotal = 2'000'000;
    std::atomic<bool> done{false};
    std::thread producer([&] {
        int src[100];
        for (int v = 0; v < kTotal;) {
            const int n = std::min(100, kTotal - v);
            for (int i = 0; i < n; i++) src[i] = v + i;
            r2.Write(src, size_t(n));
            v += n;
        }
        done = true;
    });
    size_t got = 0;
    int last = -1;
    bool increasing = true;
    int dst[256];
    for (;;) {
        const bool finished = done.load();
        const size_t n = r2.Read(dst, 256);
        for (size_t i = 0; i < n; i++) {
            increasing &= dst[i] > last;
            last = dst[i];
        }
        got += n;
        if (finished && n == 0) break;
    }
    producer.join();
    CHECK(increasing);
    CHECK(got + r2.Dropped() == size_t(kTotal));
}

static void TestAudioReorder() {
    const uint8_t payload[3] = {1, 2, 3};
    std::vector<ReorderedAudioPacket> ready;
    auto seqs = [&] {
        std::vector<int64_t> s;  // PLC as negative
        for (const auto& p : ready) s.push_back(p.isPlc ? -int64_t(p.sequence) : int64_t(p.sequence));
        ready.clear();
        return s;
    };
    using V = std::vector<int64_t>;
    // In order: each packet comes out immediately.
    {
        AudioReorderBuffer rb;
        for (uint32_t s = 100; s < 105; s++) {
            rb.Push(s, 480, payload, 3, ready);
            CHECK(ready.size() == 1 && ready[0].sequence == s && !ready[0].isPlc && ready[0].opus.size() == 3);
            ready.clear();
        }
    }
    // One packet late (11 before 10): held, then both in order, no PLC.
    {
        AudioReorderBuffer rb;
        rb.Push(9, 480, payload, 3, ready);
        rb.Push(11, 480, payload, 3, ready);
        rb.Push(10, 480, payload, 3, ready);
        rb.Push(12, 480, payload, 3, ready);
        CHECK(seqs() == V({9, 10, 11, 12}));
    }
    // Two reorders in a row (pairs swapped twice) with the default depth, and a packet
    // two slots late with depth 3: all recovered without PLC.
    {
        AudioReorderBuffer rb;
        for (uint32_t s : {1u, 3u, 2u, 5u, 4u, 6u}) rb.Push(s, 480, payload, 3, ready);
        CHECK(seqs() == V({1, 2, 3, 4, 5, 6}));
        AudioReorderBuffer deep(3);
        for (uint32_t s : {1u, 3u, 4u, 2u, 5u}) deep.Push(s, 480, payload, 3, ready);
        CHECK(seqs() == V({1, 2, 3, 4, 5}));
    }
    // A real loss: once the hold span is full, the gap is concealed and play continues.
    {
        AudioReorderBuffer rb;
        rb.Push(1, 960, payload, 3, ready);
        rb.Push(3, 960, payload, 3, ready);  // 2 missing, hold
        CHECK(seqs() == V({1}));
        rb.Push(4, 960, payload, 3, ready);  // span reached: PLC 2, then 3, 4
        CHECK(ready.size() == 3 && ready[0].isPlc && ready[0].frameSamples == 960);
        CHECK(seqs() == V({-2, 3, 4}));
        rb.Push(2, 960, payload, 3, ready);  // too late now: dropped
        CHECK(seqs().empty());
    }
    // Duplicates (of played and of held packets) are suppressed.
    {
        AudioReorderBuffer rb;
        rb.Push(5, 480, payload, 3, ready);
        rb.Push(5, 480, payload, 3, ready);
        rb.Push(7, 480, payload, 3, ready);
        rb.Push(7, 480, payload, 3, ready);
        rb.Push(6, 480, payload, 3, ready);
        rb.Push(6, 480, payload, 3, ready);
        CHECK(seqs() == V({5, 6, 7}));
        CHECK(rb.HeldCount() == 0);
    }
    // Stream restart (sequence jumps far back or forward) resyncs instead of stalling.
    {
        AudioReorderBuffer rb;
        rb.Push(10000, 480, payload, 3, ready);
        rb.Push(10002, 480, payload, 3, ready);  // held
        rb.Push(0, 480, payload, 3, ready);      // sender restarted
        rb.Push(1, 480, payload, 3, ready);
        CHECK(seqs() == V({10000, 0, 1}));
        CHECK(rb.HeldCount() == 0);
        rb.Push(5000, 480, payload, 3, ready);  // far forward
        rb.Push(5001, 480, payload, 3, ready);
        CHECK(seqs() == V({5000, 5001}));
        // Sequence wrap-around is just "next".
        AudioReorderBuffer wrap;
        wrap.Push(0xFFFFFFFFu, 480, payload, 3, ready);
        wrap.Push(1, 480, payload, 3, ready);
        wrap.Push(0, 480, payload, 3, ready);
        CHECK(seqs() == V({0xFFFFFFFFll, 0, 1}));
        rb.Reset();
        rb.Push(42, 480, payload, 3, ready);
        CHECK(seqs() == V({42}));
    }
    // A long burst of loss: PLC is capped, then playback skips to what is held.
    {
        AudioReorderBuffer rb(2, 5);
        rb.Push(0, 480, payload, 3, ready);
        rb.Push(20, 480, payload, 3, ready);
        const V s = seqs();
        int plc = 0;
        for (int64_t v : s) plc += v < 0 ? 1 : 0;
        CHECK(plc == 5);
        CHECK(!s.empty() && s.back() == 20);
        CHECK(rb.NextSequence() == 21);
    }
}

#ifdef RC_TEST_RNNOISE
static void TestRnnoise() {
    DenoiseState* st = rnnoise_create(nullptr);
    CHECK(st != nullptr);
    if (!st) return;
    CHECK(rnnoise_get_frame_size() == 480);
    float in[480], out[480];
    std::mt19937 rng(3);
    std::normal_distribution<float> noise(0, 2000);
    double inE = 0, outE = 0;
    for (int f = 0; f < 200; f++) {
        for (float& v : in) v = noise(rng);
        const float vad = rnnoise_process_frame(st, out, in);
        CHECK(vad >= 0.f && vad <= 1.f);
        if (f >= 100)
            for (int i = 0; i < 480; i++) {
                inE += double(in[i]) * in[i];
                outE += double(out[i]) * out[i];
            }
    }
    CHECK(outE < 0.5 * inE);  // stationary white noise is suppressed
    rnnoise_destroy(st);
}
#endif

// Reordering: parity first must not lose the frame's flags; pacing spreads a frame out.
static void TestVideoReassemblyOrder() {
    std::vector<ReceivedFrame> done;
    VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
    const uint8_t payload[] = {0, 0, 'a', 'b', 'c', 'd'};  // no metadata
    VideoFragmentHeader h{};
    h.streamId = 1;
    h.codec = uint8_t(VideoCodec::HEVC);
    h.frameFlags = kVideoKeyframe;
    h.fecGroupSize = 2;
    h.frameIndex = 7;
    h.fragmentCount = 2;
    h.frameSize = sizeof(payload);
    VideoParityHeader ph{};
    ph.streamId = 1;
    ph.fecGroupSize = 2;
    ph.groupIndex = 0;
    ph.frameIndex = 7;
    ph.fragmentCount = 2;
    ph.lastFragmentSize = 3;
    ph.frameSize = sizeof(payload);
    std::vector<uint8_t> parity(sizeof(ph) + 3);
    std::memcpy(parity.data(), &ph, sizeof(ph));
    for (int i = 0; i < 3; i++) parity[sizeof(ph) + i] = uint8_t(payload[i] ^ payload[i + 3]);
    r.HandleParity(parity.data(), parity.size());
    std::vector<uint8_t> frag(sizeof(h) + 3);
    h.fragmentIndex = 0;
    std::memcpy(frag.data(), &h, sizeof(h));
    std::memcpy(frag.data() + sizeof(h), payload, 3);
    r.HandleFragment(frag.data(), frag.size());
    h.fragmentIndex = 1;
    std::memcpy(frag.data(), &h, sizeof(h));
    std::memcpy(frag.data() + sizeof(h), payload + 3, 3);
    r.HandleFragment(frag.data(), frag.size());
    CHECK(done.size() == 1);
    if (!done.empty()) {
        CHECK(done[0].codec == VideoCodec::HEVC);
        CHECK(done[0].flags == kVideoKeyframe);
        CHECK(done[0].firstFragmentNs <= done[0].completeNs);
    }

    // Last fragment arriving first (with uneven tail length) and FEC recovery when fragment 0 is lost.
    done.clear();
    const uint16_t metaLen = 4;
    std::vector<uint8_t> raw(2 + metaLen + 11);  // total = 17 bytes -> 3 fragments of 7, 7, 3
    std::memcpy(raw.data(), &metaLen, 2);
    for (size_t i = 2; i < raw.size(); i++) raw[i] = uint8_t(0x30 + i);
    VideoFragmentHeader h2{};
    h2.streamId = 1;
    h2.codec = uint8_t(VideoCodec::HEVC);
    h2.frameFlags = kVideoHasPose;
    h2.fecGroupSize = 3;
    h2.frameIndex = 8;
    h2.fragmentCount = 3;
    h2.frameSize = uint32_t(raw.size());
    VideoParityHeader ph2{};
    ph2.streamId = 1;
    ph2.fecGroupSize = 3;
    ph2.groupIndex = 0;
    ph2.frameIndex = 8;
    ph2.fragmentCount = 3;
    ph2.lastFragmentSize = 3;
    ph2.frameSize = uint32_t(raw.size());
    std::vector<uint8_t> parity2(sizeof(ph2) + 7, 0);
    std::memcpy(parity2.data(), &ph2, sizeof(ph2));
    for (size_t i = 0; i < 7; i++) {
        uint8_t v = raw[i] ^ raw[7 + i];
        if (i < 3) v ^= raw[14 + i];
        parity2[sizeof(ph2) + i] = v;
    }
    // Deliver fragment 2 (short last fragment) FIRST, then fragment 1, then parity (recovering fragment 0).
    std::vector<uint8_t> f2(sizeof(h2) + 3);
    h2.fragmentIndex = 2;
    std::memcpy(f2.data(), &h2, sizeof(h2));
    std::memcpy(f2.data() + sizeof(h2), raw.data() + 14, 3);
    r.HandleFragment(f2.data(), f2.size());
    std::vector<uint8_t> f1(sizeof(h2) + 7);
    h2.fragmentIndex = 1;
    std::memcpy(f1.data(), &h2, sizeof(h2));
    std::memcpy(f1.data() + sizeof(h2), raw.data() + 7, 7);
    r.HandleFragment(f1.data(), f1.size());
    r.HandleParity(parity2.data(), parity2.size());
    CHECK(done.size() == 1);
    if (!done.empty()) {
        CHECK(done[0].metadata.size() == metaLen);
        CHECK(done[0].bitstream.size() == 11);
        CHECK(std::memcmp(done[0].metadata.data(), raw.data() + 2, metaLen) == 0);
        CHECK(std::memcmp(done[0].bitstream.data(), raw.data() + 2 + metaLen, 11) == 0);
    }

    // Parity packet arriving first, then fragment 0 and 2 (recovering fragment 1) on a new frame.
    done.clear();
    h2.frameIndex = 9;
    ph2.frameIndex = 9;
    std::memcpy(parity2.data(), &ph2, sizeof(ph2));
    r.HandleParity(parity2.data(), parity2.size());
    std::vector<uint8_t> f0(sizeof(h2) + 7);
    h2.fragmentIndex = 0;
    std::memcpy(f0.data(), &h2, sizeof(h2));
    std::memcpy(f0.data() + sizeof(h2), raw.data(), 7);
    r.HandleFragment(f0.data(), f0.size());
    h2.fragmentIndex = 2;
    std::memcpy(f2.data(), &h2, sizeof(h2));
    r.HandleFragment(f2.data(), f2.size());
    CHECK(done.size() == 1);
    if (!done.empty()) {
        CHECK(done[0].metadata.size() == metaLen);
        CHECK(done[0].bitstream.size() == 11);
        CHECK(std::memcmp(done[0].bitstream.data(), raw.data() + 2 + metaLen, 11) == 0);
    }
}

static void TestPacing() {
    UdpSocket a, b;
    CHECK(a.Open(0) && b.Open(0));
    auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey, "t");
    Connection conn(&a, NetAddress{0x7F000001, b.LocalPort()}, 1, keys, true, kMaxDatagramLan);
    VideoPacketizer p(&conn);
    p.SetFecPercent(0);
    std::vector<uint8_t> data(100000);
    DesktopFrameMetadata meta{};
    int64_t t = NowNs();
    p.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), data.data(), data.size());
    const double unpacedMs = NsToMs(NowNs() - t);
    p.SetPacingKbps(8000);  // 100 kB at 1 MB/s: about 100 ms
    t = NowNs();
    p.SendFrame(1, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), data.data(), data.size());
    const double pacedMs = NsToMs(NowNs() - t);
    std::printf("pacing: %.1f ms unpaced, %.1f ms at 8 Mbit/s\n", unpacedMs, pacedMs);
    CHECK(pacedMs > 80 && pacedMs < 130);
}

static void TestAddresses() {
    NetAddress a;
    CHECK(NetAddress::ParseEndpoint("192.168.1.20:38711", a) && !a.v6 && a.ip == 0xC0A80114 && a.port == 38711);
    CHECK(a.ToString() == "192.168.1.20:38711");
    CHECK(NetAddress::ParseEndpoint("[2001:db8::20]:38711", a) && a.v6 && a.port == 38711 && a.IsGlobalV6());
    CHECK(a.ToString() == "[2001:db8::20]:38711");
    NetAddress b;
    CHECK(NetAddress::ParseEndpoint(a.ToString(), b) && b == a);
    CHECK(!NetAddress::ParseEndpoint("2001:db8::20", a));  // IPv6 without brackets/port
    CHECK(!NetAddress::ParseEndpoint("1.2.3.4", a));
    CHECK(!NetAddress::ParseEndpoint("1.2.3.4:99999", a));
    CHECK(!NetAddress::Parse("", 1, a));  // empty host must not resolve to this machine
    CHECK(NetAddress::Parse("[fe80::1]", 5, a) && a.v6 && !a.IsGlobalV6());
    CHECK(IsPrivateLan(0x0A000001) && IsPrivateLan(0xAC100001) && IsPrivateLan(0xC0A80001) && !IsPrivateLan(0x08080808));
    CHECK(IsCgnat(0x64410001) && !IsCgnat(0x64000001));  // 100.65.0.1 yes, 100.0.0.1 no
    const NetAddress empty{}, one{1, 1};
    CHECK(!empty.valid() && one.valid());

    // One dual-stack socket talks to IPv4 and IPv6 peers; IPv4 senders show up as plain IPv4.
    UdpSocket s, v4peer, v6peer;
    CHECK(s.Open(0) && v4peer.Open(0) && v6peer.Open(0));
    if (!s.DualStack()) {
        std::printf("note: no IPv6 on this system, skipping dual-stack checks\n");
        return;
    }
    uint8_t buf[64];
    NetAddress from;
    const NetAddress sV4{0x7F000001, s.LocalPort()};
    CHECK(v4peer.SendTo(sV4, "four", 4));
    CHECK(s.RecvFrom(buf, sizeof(buf), from, 1000) == 4 && !from.v6 && from.ip == 0x7F000001 &&
          from.port == v4peer.LocalPort());
    NetAddress sV6;
    CHECK(NetAddress::Parse("::1", s.LocalPort(), sV6) && sV6.v6);
    CHECK(v6peer.SendTo(sV6, "six", 3));
    CHECK(s.RecvFrom(buf, sizeof(buf), from, 1000) == 3 && from.v6 && from.port == v6peer.LocalPort());
    CHECK(s.SendTo(from, "back", 4));  // reply over IPv6
    NetAddress back;
    CHECK(v6peer.RecvFrom(buf, sizeof(buf), back, 1000) == 4 && back.v6 && back.port == s.LocalPort());
}

// An open hand, palm down, fingers along -Z, with the wrist 5 cm behind the palm.
static void FlatHand(int hand, rc::Pose joints[rc::kHandJointCount]) {
    const float side = hand == 0 ? 1.f : -1.f;  // the thumb's side
    for (int i = 0; i < rc::kHandJointCount; i++) joints[i] = {{0, 0, 0, 1}, {0, 0, 0}};
    joints[1].position[2] = 0.05f;
    for (int finger = 1; finger <= 4; finger++) {
        const int base = 1 + finger * 5;
        const float x = side * (0.03f - 0.02f * float(finger - 1));
        for (int i = 0; i < 5; i++) {
            joints[base + i].position[0] = x;
            joints[base + i].position[2] = 0.035f - 0.04f * float(i);
        }
    }
    for (int i = 0; i < 4; i++) {
        joints[2 + i].position[0] = side * 0.04f;
        joints[2 + i].position[2] = 0.03f - 0.03f * float(i);
    }
}

static void TestHandSkeleton() {
    rc::Pose joints[rc::kHandJointCount], bones[rc::kHandBoneCount];
    for (int hand = 0; hand < 2; hand++) {
        FlatHand(hand, joints);
        rc::HandJointsToBones(hand, joints, bones);
        const float along = hand == 0 ? 1.f : -1.f;
        // Finger bones lie along +X on the left hand and -X on the right, as in SteamVR's own poses.
        for (int i : {7, 8, 9, 10, 12, 17, 22}) {
            CHECK(std::fabs(bones[i].position[0] - along * 0.04f) < 1e-4f);
            CHECK(std::fabs(bones[i].position[1]) < 1e-4f);
            CHECK(std::fabs(bones[i].position[2]) < 1e-4f);
            CHECK(std::fabs(bones[i].orientation[3] - 1) < 1e-4f);
        }
        // SteamVR's open hand has the index metacarpal 2.7 cm from the wrist's y, 1.5 cm in z.
        CHECK(std::fabs(bones[6].position[1] - 0.03f) < 0.012f);
        CHECK(std::fabs(bones[6].position[2] - 0.015f) < 0.012f);
        // SteamVR's held hand has the wrist 3.4 cm to the side, 3.7 cm up and 16.5 cm behind the controller.
        CHECK(std::fabs(bones[1].position[0] + along * 0.034f) < 0.03f);
        CHECK(std::fabs(bones[1].position[1] - 0.0365f) < 0.03f);
        CHECK(std::fabs(bones[1].position[2] - 0.1647f) < 0.03f);
        // The wrist's orientation is close to the one in SteamVR's held pose.
        const float sw = hand == 0 ? 1.f : -1.f;
        const float q[4] = {-0.078608f * 1, -0.920279f * sw, 0.379296f * sw, -0.055147f};
        const float dot = std::fabs(bones[1].orientation[0] * q[0] + bones[1].orientation[1] * q[1] +
                                    bones[1].orientation[2] * q[2] + bones[1].orientation[3] * q[3]);
        CHECK(dot > 0.8f);
        CHECK(rc::HandGrip(joints) == 0);
        // The controller's pose stays the same distance from the palm on both hands.
        rc::Pose palm{{0, 0, 0, 1}, {0.1f, 1.2f, -0.3f}};
        const rc::Pose device = rc::HandDevicePose(hand, palm);
        const float dx = device.position[0] - palm.position[0], dy = device.position[1] - palm.position[1],
                    dz = device.position[2] - palm.position[2];
        CHECK(std::fabs(std::sqrt(dx * dx + dy * dy + dz * dz) - std::sqrt(0.04f * 0.04f + 0.02f * 0.02f + 0.13f * 0.13f)) < 1e-3f);

        // Closing the lower three fingers grips; the index alone doesn't.
        for (int finger = 2; finger <= 4; finger++) {
            const int base = 1 + finger * 5;
            for (int i = 1; i < 4; i++) {
                const float half = 0.6f * float(i) / 2;
                joints[base + i].orientation[0] = std::sin(half);
                joints[base + i].orientation[3] = std::cos(half);
            }
        }
        CHECK(rc::HandFingerCurl(joints, 1) == 0);
        CHECK(rc::HandFingerCurl(joints, 2) > 0.5f);
        CHECK(rc::HandGrip(joints) > 0.1f);
    }
}

static void TestSubnetHosts() {
    const uint32_t ip = (192u << 24) | (168u << 16) | (178u << 8) | 110u;
    const auto all = rc::SubnetHosts(ip, 0xFFFFFF00u, 4096);
    CHECK(all.size() == 253);  // 256 less the network, the broadcast and ourselves
    CHECK(all[0] == ip - 1 && all[1] == ip + 1);
    bool bad = false;
    for (const uint32_t h : all) bad = bad || h == ip || (h & 255) == 0 || (h & 255) == 255 || (h >> 8) != (ip >> 8);
    CHECK(!bad);
    // A wide network: the nearest ones, and no more than asked.
    const auto wide = rc::SubnetHosts(ip, 0xFFFF0000u, 1024);
    CHECK(wide.size() == 1024);
    CHECK(wide.back() >> 16 == ip >> 16);
    // At the edge of the subnet it still finds them all.
    CHECK(rc::SubnetHosts((ip & 0xFFFFFF00u) | 1u, 0xFFFFFF00u, 4096).size() == 253);
    CHECK(rc::SubnetHosts((10u << 24) | 1u, 0xFFFFFFFCu, 10).size() == 1);  // a /30 has one other host
    CHECK(rc::SubnetHosts(ip, 0xFFFFFFFFu, 10).empty());
    CHECK(rc::SubnetHosts(ip, 0xFFFFFFFEu, 10).empty());
    // Tailscale's range is a tunnel wherever it's routed; loopback never is.
    CHECK(rc::RoutesThroughTunnel((100u << 24) | (64u << 16) | 1u));
    CHECK(!rc::RoutesThroughTunnel((127u << 24) | 1u));
    printf("subnet hosts OK\n");
}

static void TestMotionRuns() {
    std::vector<int8_t> grid(2 * 1000, 0);
    grid[2 * 3] = 5;
    grid[2 * 3 + 1] = -7;
    for (int i = 400; i < 800; i++) grid[2 * i] = int8_t(i % 100 + 1);
    std::vector<uint8_t> runs;
    rc::EncodeMotionRuns(grid.data(), 1000, runs);
    std::vector<int8_t> back;
    CHECK(rc::DecodeMotionRuns(runs.data(), runs.size(), 1000, back));
    CHECK(back == grid);
    // A still picture costs next to nothing; damaged data is refused.
    std::vector<int8_t> still(2 * 1000, 0);
    std::vector<uint8_t> stillRuns;
    rc::EncodeMotionRuns(still.data(), 1000, stillRuns);
    CHECK(stillRuns.size() < 16);
    CHECK(!rc::DecodeMotionRuns(runs.data(), runs.size() - 1, 1000, back));
    CHECK(!rc::DecodeMotionRuns(runs.data(), runs.size(), 999, back));
}

// An Ogg Opus file of a stereo sine, built the way an encoder lays it out (no CRCs: the
// reader doesn't check them).
static rc::TrackData MakeOggOpus(double hz, int packets, int trimEnd) {
    std::vector<uint8_t> file;
    int64_t pageNo = 0;
    auto page = [&](const std::vector<std::vector<uint8_t>>& ps, uint64_t granule, uint8_t flags) {
        std::vector<uint8_t> lacing;
        for (const auto& p : ps) {
            size_t n = p.size();
            for (; n >= 255; n -= 255) lacing.push_back(255);
            lacing.push_back(uint8_t(n));
        }
        const uint8_t head[] = {'O', 'g', 'g', 'S', 0, flags};
        file.insert(file.end(), head, head + 6);
        for (int i = 0; i < 8; i++) file.push_back(uint8_t(granule >> (8 * i)));
        for (int i = 0; i < 4; i++) file.push_back(uint8_t(i == 0 ? 1 : 0));  // serial
        for (int i = 0; i < 4; i++) file.push_back(uint8_t(pageNo >> (8 * i)));
        for (int i = 0; i < 4; i++) file.push_back(0);  // CRC
        file.push_back(uint8_t(lacing.size()));
        file.insert(file.end(), lacing.begin(), lacing.end());
        for (const auto& p : ps) file.insert(file.end(), p.begin(), p.end());
        pageNo++;
    };
    const int preSkip = 312;
    std::vector<uint8_t> opusHead = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, uint8_t(preSkip & 255), uint8_t(preSkip >> 8),
                                     0x80, 0xBB, 0, 0, 0, 0, 0};
    page({opusHead}, 0, 2);
    std::vector<uint8_t> tags = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0, 0, 0, 0, 0, 0, 0, 0};
    page({tags}, 0, 0);
    AudioEncoder enc;
    enc.Init(48000, 2, 96000, false);
    std::vector<std::vector<uint8_t>> pending;
    int16_t pcm[960 * 2];
    uint8_t buf[4000];
    int64_t t = 0;
    for (int k = 0; k < packets; k++) {
        for (int i = 0; i < 960; i++, t++) pcm[2 * i] = pcm[2 * i + 1] = int16_t(8000 * std::sin(6.2831853 * hz * double(t) / 48000));
        const int n = enc.Encode(pcm, 960, buf, sizeof(buf));
        pending.emplace_back(buf, buf + std::max(n, 0));
        const bool last = k == packets - 1;
        if (pending.size() == 50 || last) {
            // The granule position counts decoded samples, the pre-skip among them.
            page(pending, uint64_t((k + 1) * 960 - (last ? trimEnd : 0)), last ? 4 : 0);
            pending.clear();
        }
    }
    return std::make_shared<const std::vector<uint8_t>>(std::move(file));
}

struct Level {
    double rms = 0;
    double hz = 0;  // from zero crossings
};

static Level Measure(const int16_t* stereo, int frames) {
    Level l;
    double sum = 0;
    int crossings = 0;
    for (int i = 0; i < frames; i++) {
        sum += double(stereo[2 * i]) * stereo[2 * i];
        if (i && (stereo[2 * i] >= 0) != (stereo[2 * i - 2] >= 0)) crossings++;
    }
    l.rms = std::sqrt(sum / frames);
    l.hz = crossings * 48000.0 / (2.0 * frames);
    return l;
}

static void TestMusic() {
    // The reader: exact length (pre-skip and the end trim honoured), and the sound itself.
    {
        rc::OggOpusReader r;
        CHECK(r.Open(MakeOggOpus(440, 120, 300)));
        CHECK(r.TotalFrames() == 120 * 960 - 300 - 312);
        std::vector<int16_t> all, chunk(1000 * 2);
        for (int n; (n = r.Read(chunk.data(), 1000)) > 0;) all.insert(all.end(), chunk.begin(), chunk.begin() + n * 2);
        CHECK(int64_t(all.size() / 2) == 120 * 960 - 300 - 312);
        const Level mid = Measure(all.data() + 48000 * 2, 4800);
        CHECK(mid.rms > 4000 && mid.rms < 7000);
        CHECK(std::abs(mid.hz - 440) < 15);
        rc::OggOpusReader bad;
        CHECK(!bad.Open(std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{'O', 'g', 'g'})));
    }

    // The mixer, 100 ms at a time.
    rc::MusicMixer mix;
    mix.SetTracks({MakeOggOpus(440, 1000, 0), MakeOggOpus(660, 1000, 0)}, 7);  // two 20 s tracks
    std::vector<int16_t> block(4800 * 2);
    auto step = [&] {
        mix.Render(block.data(), 4800);
        return Measure(block.data(), 4800);
    };
    CHECK(mix.Idle());
    mix.SetActive(true);
    const Level first = step();
    std::vector<Level> levels;
    for (int i = 0; i < 59; i++) levels.push_back(step());
    CHECK(first.rms < levels[50].rms * 0.3);  // faded in, not started at full level
    const double played = levels.back().hz;
    CHECK(std::abs(played - 440) < 15 || std::abs(played - 660) < 15);

    // Connected: silent within 2 s, and done.
    mix.SetActive(false);
    Level l;
    for (int i = 0; i < 20; i++) l = step();
    CHECK(l.rms < levels.back().rms * 0.1);  // the last 100 ms of the fade
    l = step();
    CHECK(l.rms < 1);
    CHECK(mix.Idle());

    // Disconnected again: a new track (here, with two, the other one), not the old one resumed.
    mix.SetActive(true);
    for (int i = 0; i < 60; i++) l = step();
    CHECK(std::abs(l.hz - played) > 100);

    // Through the end of that track into the next: no gap, no dip, no jump in loudness.
    double low = 1e9, high = 0;
    for (int i = 0; i < 200; i++) {
        l = step();
        low = std::min(low, l.rms);
        high = std::max(high, l.rms);
    }
    CHECK(low > 4000);
    CHECK(high < 7500);
    CHECK(std::abs(l.hz - played) < 15);  // and it's the other track again
    std::printf("music OK\n");
}

// The path a Quest on a USB cable takes: IPv6 link-local only, asking every device on the
// link. A socket that joined ff02::1 on an adapter hears what's sent there, from an address
// that carries the adapter as its scope, and can answer it directly.
static void TestLinkLocalDiscovery() {
    CHECK(rc::NetAddress::AllNodesV6(9, 3).ToString() == "[ff02::1%3]:9");
    rc::NetAddress ll;
    CHECK(rc::NetAddress::Parse("fe80::1", 5, ll) && ll.IsLinkLocalV6() && !ll.IsGlobalV6());
    rc::UdpSocket listener, sender;
    if (!listener.OpenV6(0) || !sender.Open(0)) {
        std::printf("link-local discovery skipped: no IPv6\n");
        return;
    }
    const uint16_t port = listener.LocalPort();
    int tried = 0, heard = 0;
    for (const auto& itf : rc::ListInterfacesV6()) {
        if (!listener.JoinGroupV6(rc::NetAddress::AllNodesV6(0, itf.index), itf.index)) continue;
        tried++;
        const char msg[] = "probe";
        sender.SendTo(rc::NetAddress::AllNodesV6(port, itf.index), msg, sizeof(msg));
        char buf[64];
        rc::NetAddress from;
        for (int i = 0; i < 10; i++) {
            const int n = listener.RecvFrom(buf, sizeof(buf), from, 50);
            if (n == int(sizeof(msg)) && from.IsLinkLocalV6()) {
                heard++;
                CHECK(from.scope == itf.index);
                // And the answer goes straight back, over the same adapter.
                CHECK(listener.SendTo(from, "announce", 8));
                char back[64];
                rc::NetAddress replyFrom;
                CHECK(sender.RecvFrom(back, sizeof(back), replyFrom, 200) == 8);
                break;
            }
        }
    }
    std::printf("link-local discovery: %d of %d adapters\n", heard, tried);
    CHECK(tried == 0 || heard > 0);
}

static void TestControllerTrackingExtensions() {
    constexpr size_t offset = sizeof(TrackingPayload) + sizeof(GazePayload) + sizeof(BatteryPayload);
    std::vector<uint8_t> packet(offset + sizeof(ControllerAimPayload) + 1);
    ControllerAimPayload source{}, decoded{};
    source.validMask = 0xff;
    source.poses[0].orientation[3] = 1;
    source.poses[1].orientation[3] = 2;
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(!ReadControllerAimExtension(packet.data(), sizeof(TrackingPayload), decoded));
    CHECK(decoded.validMask == 0);
    CHECK(!ReadControllerAimExtension(packet.data(), offset, decoded));
    CHECK(!ReadControllerAimExtension(packet.data(), offset + sizeof(source) - 1, decoded));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 3);
    CHECK(decoded.poses[1].orientation[3] == 1);
    source.poses[0].orientation[0] = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 2);
    source.poses[1].position[0] = std::numeric_limits<float>::infinity();
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 0);
    CHECK(!ReadControllerAimExtension(nullptr, packet.size(), decoded));
    // Battery and aim together, as the headset sends them: neither overwrites the other.
    const BatteryPayload battery{kBatteryMagic, {{0.5f, kBatteryValid}, {}, {}}};
    std::memcpy(packet.data() + sizeof(TrackingPayload) + sizeof(GazePayload), &battery, sizeof(battery));
    BatteryPayload batteryDecoded{};
    CHECK(ReadBatteryExtension(packet.data(), packet.size(), batteryDecoded));
    CHECK(batteryDecoded.devices[0].level == 0.5f);
    source.poses[1].position[0] = 0;
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 2);
    CHECK(IsControllerProfilePath("/interaction_profiles/bytedance/pico4_controller"));
    CHECK(IsControllerProfilePath(""));
    CHECK(!IsControllerProfilePath("pico4"));
    std::string embeddedNull = "/interaction_profiles/x";
    embeddedNull.push_back('\0');
    embeddedNull += "junk";
    CHECK(!IsControllerProfilePath(embeddedNull));
    CHECK(!IsControllerProfilePath("/interaction_profiles/" + std::string(256, 'x')));
}

static void TestBatteryExtension() {
    CHECK(PicoBatteryLevel(1).level == 0.2f);
    CHECK(PicoBatteryLevel(3).level == 0.6f);
    CHECK(PicoBatteryLevel(5).level == 1.f);
    for (float level : {0.f, -1.f, 6.f, 2.5f, std::numeric_limits<float>::quiet_NaN()})
        CHECK(PicoBatteryLevel(level).flags == 0);
    constexpr size_t offset = sizeof(TrackingPayload) + sizeof(GazePayload);
    std::vector<uint8_t> packet(offset + sizeof(BatteryPayload));
    BatteryPayload decoded{}, source{kBatteryMagic, {{0, kBatteryValid}, {0.9f, kBatteryValid | kBatteryCharging}, {1, kBatteryValid | kBatteryChargingKnown | kBatteryCharging}}};
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadBatteryExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.devices[0].flags == kBatteryValid && decoded.devices[0].level == 0);
    CHECK(decoded.devices[1].flags == kBatteryValid);  // no inferred charging state
    CHECK(decoded.devices[2].flags == 7 && decoded.devices[2].level == 1);
    packet[offset] ^= 1;
    CHECK(!ReadBatteryExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.devices[1].flags == 0);
    packet[offset] ^= 1;
    CHECK(!ReadBatteryExtension(packet.data(), offset, decoded));  // old peer
    CHECK(decoded.devices[0].flags == 0);
    CHECK(!ReadBatteryExtension(packet.data(), packet.size() - 1, decoded));
    CHECK(!ReadBatteryExtension(nullptr, packet.size(), decoded));
    for (float level : {-1.f, 1.01f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()})
        CHECK(SanitizeBattery({level, kBatteryValid}).flags == 0);
    CHECK(SanitizeBattery({0.8f, kBatteryChargingKnown | kBatteryCharging}).flags == 0);
    CHECK(SanitizeBattery({0.8f, kBatteryValid | 0x80000000u}).flags == kBatteryValid);
}

static void TestVideoReassemblyReorderAndLoss() {
    std::vector<ReceivedFrame> done;
    VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
    const uint8_t payload[] = {0, 0, 'w', 'x', 'y', 'z'};
    auto sendFrag = [&](uint32_t frameIdx, uint16_t fragIdx, bool key = false) {
        VideoFragmentHeader h{};
        h.streamId = 1;
        h.codec = uint8_t(VideoCodec::HEVC);
        h.frameFlags = key ? kVideoKeyframe : 0;
        h.fecGroupSize = 2;
        h.frameIndex = frameIdx;
        h.fragmentCount = 2;
        h.fragmentIndex = fragIdx;
        h.frameSize = sizeof(payload);
        std::vector<uint8_t> pkt(sizeof(h) + 3);
        std::memcpy(pkt.data(), &h, sizeof(h));
        std::memcpy(pkt.data() + sizeof(h), payload + fragIdx * 3, 3);
        r.HandleFragment(pkt.data(), pkt.size());
    };
    auto sendParity = [&](uint32_t frameIdx) {
        VideoParityHeader ph{};
        ph.streamId = 1;
        ph.fecGroupSize = 2;
        ph.groupIndex = 0;
        ph.frameIndex = frameIdx;
        ph.fragmentCount = 2;
        ph.lastFragmentSize = 3;
        ph.frameSize = sizeof(payload);
        std::vector<uint8_t> parity(sizeof(ph) + 3);
        std::memcpy(parity.data(), &ph, sizeof(ph));
        for (int i = 0; i < 3; i++) parity[sizeof(ph) + i] = uint8_t(payload[i] ^ payload[i + 3]);
        r.HandleParity(parity.data(), parity.size());
    };

    // Frame 1 arrives only partially; frame 2 finishes first and should wait within reorder grace.
    sendFrag(1, 0, true);
    sendFrag(2, 0);
    sendFrag(2, 1);
    // Trailing parity/duplicate fragment while frame 2 sits in m_completed must not recreate m_pending[2].
    sendParity(2);
    sendFrag(2, 0);
    CHECK(done.empty());
    // Frame 1 finishes before grace expiry: both flush in order with zero reported loss.
    sendFrag(1, 1, true);
    CHECK(done.size() == 2);
    if (done.size() == 2) {
        CHECK(done[0].frameIndex == 1);
        CHECK(done[1].frameIndex == 2);
    }
    {
        const ReassemblyStats s1 = r.TakeStats();
        CHECK(s1.framesLost == 0);
        CHECK(s1.fragmentsLost == 0);
    }

    // Real loss: frame 5 expires, then frame 6 completes -> monotonic count stays at 1 lost frame total.
    // First test steady-state (m_hasComplete == true) reordering on frames 3 & 4.
    done.clear();
    sendFrag(3, 0);
    sendFrag(4, 0);
    sendFrag(4, 1);
    sendParity(4);
    CHECK(done.empty());
    sendFrag(3, 1);
    CHECK(done.size() == 2);
    if (done.size() == 2) {
        CHECK(done[0].frameIndex == 3);
        CHECK(done[1].frameIndex == 4);
    }
    {
        const ReassemblyStats s2 = r.TakeStats();
        CHECK(s2.framesLost == 0);
        CHECK(s2.fragmentsLost == 0);
    }

    done.clear();
    sendFrag(5, 0);
    CHECK(r.Expire(NowNs() + 100'000'000LL, 20'000'000LL));
    {
        const ReassemblyStats s3 = r.TakeStats();
        CHECK(s3.framesLost == 1);
    }
    sendFrag(6, 0);
    sendFrag(6, 1);
    CHECK(done.size() == 1 && done[0].frameIndex == 6);
    {
        const ReassemblyStats s4 = r.TakeStats();
        CHECK(s4.framesLost == 0);
    }
    CHECK(!r.Expire(NowNs(), 20'000'000LL));

    // Reorder grace expires after 4 ms: a dropped older frame no longer blocks newer frames for
    // an entire 90 Hz / 120 Hz display period, and flushed frames carry the flush timestamp.
    done.clear();
    const int64_t graceStartNs = NowNs();
    sendFrag(7, 0);
    sendFrag(8, 0);
    sendFrag(8, 1);
    CHECK(done.empty());
    while (NowNs() - graceStartNs < 5'000'000LL) SleepMs(1);
    sendFrag(9, 0);
    sendFrag(9, 1);
    CHECK(done.size() == 2);
    if (done.size() == 2) {
        CHECK(done[0].frameIndex == 8);
        CHECK(done[1].frameIndex == 9);
        CHECK(done[0].completeNs - done[0].firstFragmentNs >= 4'000'000LL);
    }
    {
        const ReassemblyStats s5 = r.TakeStats();
        CHECK(s5.framesLost == 1);
        CHECK(s5.fragmentsLost == 1);
    }
    // An urgent request already recovered the gap before periodic feedback.
    sendFrag(10, 0, true);
    sendFrag(10, 1, true);
    CHECK(!r.Expire(NowNs(), 20'000'000LL));
    // A keyframe can itself jump a gap. Still count the missing data.
    sendFrag(11, 0);
    sendFrag(12, 0, true);
    sendFrag(12, 1, true);
    CHECK(!r.Expire(NowNs(), 20'000'000LL));
    const auto recovered = r.TakeStats();
    CHECK(recovered.framesLost == 1 && recovered.fragmentsLost == 1);
    sendFrag(14, 0);
    sendFrag(14, 1);
    CHECK(r.Expire(NowNs(), 20'000'000LL));
}

int main() {
    TestControllerTrackingExtensions();
    TestBatteryExtension();
    TestLinkLocalDiscovery();
    TestMusic();
    TestMotionRuns();
    TestHandSkeleton();
    NetInit();
    TestAddresses();
    TestDiscovery();
    TestSubnetHosts();
    TestAudio();
    TestAudioEncoderConfig();
    TestJitterBufferSmooth();
    TestMicPreprocessor();
    TestMicResampler();
    TestSpscRing();
    TestAudioReorder();
#ifdef RC_TEST_RNNOISE
    TestRnnoise();
#endif
    TestIdentity();
    TestVideoReassemblyOrder();
    TestVideoReassemblyReorderAndLoss();
    TestPacing();
    TestHandshakeAndTransport();
    std::printf(g_failures ? "%d FAILURES\n" : "ALL TESTS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
