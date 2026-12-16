// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/abi.h"
#include "nxrt/dispatch.h"
#include "nxrt/game.h"
#include "nxrt/movie_vdec.h"
#include "nxrt/video_codec.h"

#include <vorbis/vorbisenc.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <initializer_list>
#include <thread>
#include <vector>

namespace nxrt::media {
void video_test_hold_worker(uint64_t guest_decoder, std::function<void(uint64_t)> before_fallback);
int64_t media_film_video_pts();
}

namespace {
void require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "retail media: %s\n", what);
        std::exit(1);
    }
}

template <class T> uint64_t address(T* p) { return reinterpret_cast<uint64_t>(p); }

uint64_t call(const char* symbol, std::initializer_list<uint64_t> args, uint64_t stack = 0) {
    const auto fn = nxrt::hle_lookup(symbol);
    require(fn != nullptr, symbol);
    Ctx ctx{};
    std::copy(args.begin(), args.end(), ctx.x);
    ctx.x[31] = stack;
    fn(&ctx);
    return ctx.x[0];
}

void audio(const std::function<void()>& advance_video = {});

void video() {
    static std::function<void(uint64_t)> on_signal;
    nxrt::hle_register("_ZN2nn2os11SignalEventEPNS0_9EventTypeE", [](Ctx* c) {
        if (on_signal) on_signal(c->x[0]);
    });
    // ffmpeg -f lavfi -i color=c=red:s=48x16 -frames:v 1 -pix_fmt yuv420p
    //        -c:v libaom-av1 -cpu-used 8 -crf 0 -b:v 0 -f obu red.obu
    constexpr uint8_t packet[] = {
        0x12,0x00,0x0a,0x0a,0x00,0x00,0x00,0x02,0x9d,0xfe,0x6d,0x7c,0x80,0x20,0x32,0x15,
        0x10,0x00,0x80,0x00,0x00,0x53,0x06,0xe6,0xb1,0xe8,0xe4,0xe4,0x6d,0x19,0x4c,0xed,
        0xe7,0xb1,0x4b,0x92,0xa0};
    constexpr int width = 48, height = 16;
    uint64_t pool[2]{}, preference[8]{}, dec[2]{}, fence[2]{}, submitted = 0;
    call("_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_9CodecModeE",
         {width, height, 0, 0, 0, 0, 0, 0, address(preference)});
    auto make_pool = [&](uint64_t* images, unsigned slots = 1) {
        require(call("_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj",
                     {address(images), 0, 0, address(preference), slots}) == 0, "image pool");
    };
    auto initialize = [&](uint64_t* decoder, uint64_t* images, unsigned slots = 1) {
        require(call("_ZN2nn5codec34InitializeAv1DecoderByRemoteMemoryEPNS0_14Av1DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE",
                     {address(decoder), 0, width, height}) == 0, "AV1 initialization");
        for (unsigned i = 0; i < slots; ++i)
            require(call("_ZN2nn5codec24RegisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj",
                         {address(decoder), i, address(images), i}) == 0, "register pool image");
        require(call("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", {address(decoder)}) == 0, "AV1 start");
    };
    make_pool(pool);
    initialize(dec, pool);
    const char* submit = "_ZN2nn5codec27SubmitAv1DecoderInputBufferEPmPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb";
    auto send_to = [&](uint64_t* decoder, uint64_t pts) {
        require(call(submit, {address(&submitted), address(decoder), address(packet), sizeof(packet), pts, 0}) == 0, "AV1 packet");
    };
    auto send = [&](uint64_t pts) { send_to(dec, pts); };
    auto drain = [&] {
        require(call(submit, {address(&submitted), address(dec), 0, 0, 0, 1}) == 0, "AV1 drain");
    };
    uint32_t index = ~0u;
    auto acquire_from = [&](uint64_t* decoder, uint64_t* sync, unsigned expected = 0) {
        require(call("_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Av1DecoderTypeE",
                     {address(&index), address(sync), address(decoder)}) == 0 && index == expected, "acquire picture");
    };
    auto release = [&](uint64_t* decoder, uint32_t slot) {
        require(call("_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16NativeSyncHandleE",
                     {address(decoder), slot, 0, 0}) == 0, "release picture");
    };
    auto acquire = [&] { acquire_from(dec, fence); };
    auto check_output = [&](int64_t expected_pts, bool end) {
        uint16_t w = 0, h = 0;
        uint8_t eos = 0;
        int64_t pts = -1;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (call("_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Av1DecoderTypeEj",
                    {address(&w), address(&h), 0, 0, address(&pts), address(&eos), address(dec), index})) {
            require(std::chrono::steady_clock::now() < deadline, "timed out waiting for decoder output");
            std::this_thread::yield();
        }
        require(eos == end && pts == expected_pts, "AV1 timestamp and end flag");
        require(end ? w == 0 && h == 0 : w == width && h == height, "AV1 dimensions");
    };
    auto receive = [&](int64_t expected_pts, bool end) {
        acquire();
        check_output(expected_pts, end);
    };
    send(42000);
    drain();
    receive(42000, false);
    std::array<uint8_t, width * height> y{};
    std::array<uint8_t, width * height / 2> uv{};
    uint64_t stack[] = {y.size(), address(uv.data()), width, uv.size()};
    require(call("_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjttttPvmmS4_mm",
                 {address(pool), index, 0, 0, width, height, address(y.data()), width}, address(stack)) == 0, "read NV12");
    require(std::all_of(y.begin(), y.end(), [](uint8_t luma) { return luma == 81; }), "NV12 luma");
    for (size_t i = 0; i < uv.size(); i += 2)
        require(uv[i] == 90 && uv[i + 1] == 240, "NV12 chroma interleave");

    auto restart = [&] {
        require(call("_ZN2nn5codec14StopAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)}) == 0, "AV1 stop");
        require(call("_ZN2nn5codec15FlushAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)}) == 0, "AV1 flush");
        require(!call("_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", {address(fence)}), "stale picture after flush");
        require(call("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)}) == 0, "AV1 restart");
    };
    // Skip without releasing the only picture. The first stream has an undelivered
    // end, and the second has more real packets than the worker can decode ahead.
    restart();
    const auto before = nxrt::media::video_codec_stats();
    for (unsigned i = 0; i < 64; ++i) send(50000 + i);
    drain();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (nxrt::media::video_codec_stats().frames_decoded < before.frames_decoded + 2) {
        require(std::chrono::steady_clock::now() < deadline, "worker did not decode ahead");
        std::this_thread::yield();
    }
    receive(50000, false);
    restart();
    send(1000);   // Replay starts at a lower timestamp.
    drain();
    receive(1000, false);
    call("_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16NativeSyncHandleE",
         {address(dec), index, 0, 0});
    receive(0, true);
    require(nxrt::media::video_codec_stats().decode_errors == before.decode_errors, "AV1 decode error during replay");

    // One slot keeps the replay's second picture waiting until the first is
    // released. Submit enough independent pictures to cover dav1d's frame delay.
    restart();
    for (int i = 0; i < 8; ++i) send(5'000'000'000);
    receive(5'000'000'000, false);
    restart();
    send(1000);
    for (int i = 0; i < 7; ++i) send(1'000'000'000);
    receive(1000, false);
    audio([&] {
        call("_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16NativeSyncHandleE",
             {address(dec), index, 0, 0});
        receive(1'000'000'000, false);
    });

    // The next fence completes inside the guest's first SignalEvent, after the
    // drain has scanned this decoder. A trailing store(0) would lose that wakeup.
    alignas(16) uint8_t event[128]{};
    call("_ZN2nn6syncpt3sdk20CreateSyncPointEventEPNS1_18SyncPointEventTypeE", {address(event)});
    auto arm_and_submit_end = [&] {
        restart();
        acquire();
        call("_ZN2nn6syncpt3sdk21RequestSyncPointEventEPNS1_18SyncPointEventTypeERKNS1_15SyncPointHandleE",
             {address(event), address(fence)});
        drain();
    };
    auto wait_for_fence = [&](uint64_t* sync) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!call("_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", {address(sync)})) {
            require(std::chrono::steady_clock::now() < until, "decoder fence never reached");
            std::this_thread::yield();
        }
    };
    auto arm_and_finish = [&] {
        arm_and_submit_end();
        wait_for_fence(fence);
    };
    int signals = 0;
    on_signal = [&](uint64_t evt) {
        require(evt == address(event), "wrong fence event");
        if (++signals == 1) arm_and_finish();
    };
    arm_and_finish();
    Ctx ctx{};
    nxrt::media::media_drain_signals(&ctx);
    require(signals == 1, "first fence signal");
    nxrt::media::media_drain_signals(&ctx);
    require(signals == 2, "fence wakeup lost during drain");

    // Hold the worker before it selects a packet. Suspend Acquire with mu dropped,
    // then reuse its only slot and arm the replacement fence before submitting EOS.
    restart();
    std::promise<uint64_t> paused;
    auto fallback = paused.get_future();
    std::promise<void> resume;
    auto resumed = resume.get_future();
    nxrt::media::video_test_hold_worker(address(dec), [&](uint64_t seq) {
        paused.set_value(seq);
        resumed.wait();
    });
    send(2000);
    uint32_t stale_index = ~0u;
    uint64_t stale_fence[2] = {1, 1};
    std::thread stale([&] {
        require(call("_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Av1DecoderTypeE",
                     {address(&stale_index), address(stale_fence), address(dec)}) == (0x6fu | (3604u << 9)),
                "stale acquire succeeded");
    });
    require(fallback.wait_for(std::chrono::seconds(3)) == std::future_status::ready, "no fallback decode");
    const uint64_t stale_seq = fallback.get();
    arm_and_submit_end();
    require(static_cast<uint32_t>(stale_seq) == index && (fence[1] >> 32) == (stale_seq >> 32) + 1,
            "replacement slot generation");
    resume.set_value();
    stale.join();
    require(!stale_index && !stale_fence[0] && !stale_fence[1], "stale acquire leaked a fence");
    require(signals == 2 && !call("_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", {address(fence)}),
            "replacement fence completed before worker resumed");
    nxrt::media::video_test_hold_worker(address(dec), {});
    wait_for_fence(fence);
    nxrt::media::media_drain_signals(&ctx);
    require(signals == 3, "replacement EOS did not wake the guest");
    check_output(0, true);
    on_signal = {};
    call("_ZN2nn6syncpt3sdk21DestroySyncPointEventEPNS1_18SyncPointEventTypeE", {address(event)});

    // A second live stream can have a lower high point than the one being
    // flushed. Its contribution must survive both that flush and a later one.
    uint64_t other[2]{}, other_pool[2]{}, other_fence[2]{};
    restart();
    for (int i = 0; i < 8; ++i) send(5'000'000'000);
    receive(5'000'000'000, false);
    make_pool(other_pool);
    initialize(other, other_pool);
    send_to(other, 3'000'000'000);
    for (int i = 0; i < 7; ++i) send_to(other, 2'000'000'000);
    acquire_from(other, other_fence);
    wait_for_fence(other_fence);
    release(other, 0);
    acquire_from(other, other_fence);
    wait_for_fence(other_fence);
    require(nxrt::media::media_film_video_pts() == 5'000'000'000, "lower stream moved the clock back");
    restart();
    require(nxrt::media::media_film_video_pts() == 3'000'000'000, "flush discarded the other stream's picture");
    for (int i = 0; i < 8; ++i) send(1000);
    receive(1000, false);
    restart();
    require(nxrt::media::media_film_video_pts() == 3'000'000'000, "flushing lower stream reset the clock");
    call("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {address(other)});
    require(nxrt::media::media_film_video_pts() == 0, "finalized stream still gates audio");
    call("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", {address(other_pool)});
    call("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)});

    // Returning slot 0 before it has a picture must leave just one pending
    // entry. Picture 3 must wait for a real release instead of replacing 1.
    make_pool(other_pool, 2);
    initialize(dec, other_pool, 2);
    acquire();
    release(dec, 0);
    acquire_from(dec, other_fence, 1);
    acquire();
    send(101);
    send(102);
    send(103);
    drain();
    wait_for_fence(fence);
    wait_for_fence(other_fence);
    check_output(101, false);
    index = 1;
    check_output(102, false);
    release(dec, 0);
    receive(103, false);
    release(dec, 1);
    acquire_from(dec, other_fence, 1);
    check_output(0, true);
    call("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)});
    call("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", {address(other_pool)});

    // EOS already ended the first film. Flush may be teardown or the beginning
    // of a replay. Only the latter owes the next audio track an end on Finalize.
    for (bool replay : {false, true}) {
        initialize(dec, pool);
        acquire();
        drain();
        wait_for_fence(fence);
        check_output(0, true);
        require(call("_ZN2nn5codec15FlushAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)}) == 0, "flush after EOS");

        uint64_t audio[2]{}, buffer[5] = {0, 256, 128, 123}, frame[8] = {address(buffer)};
        uint64_t list[] = {address(frame)};
        require(call("_ZN5movie12AudioDecoder10InitializeEPvmN2nn5movie13MediaMimeTypeENS_24AudioDecoderOutputFormatENS_14AudioCodecModeE",
                     {address(audio), 0, 0, 66, 2, 1}) == 0, "replacement audio init");
        call("_ZN5movie12AudioDecoder18RegisterAudioFrameEPPNS_10AudioFrameEi", {address(audio), address(list), 1});
        call("_ZN5movie12AudioDecoder5FlushEv", {address(audio)});
        if (replay) {
            // Flush while started does not require another Start. Decode real
            // input, then finalize before the demuxer supplies an end marker.
            for (unsigned i = 0; i < 8; ++i) send(1000 + i);
            receive(1000, false);
        } else {
            nxrt::media::adec_test_seed_ready(address(audio), 1);
            require(nxrt::media::adec_test_take_output_signal(address(audio)), "replacement audio not ready");
        }
        call("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)});
        require(nxrt::media::adec_test_take_output_signal(address(audio)) == replay,
                replay ? "early replay finalize missed audio EOS" : "old finalize signaled replacement audio");
        uint64_t got = 0;
        require(call("_ZN5movie12AudioDecoder17AcquireAudioFrameEPPNS_10AudioFrameEPi",
                     {address(audio), address(&got), 0}) == 0 && got == address(frame), "replacement audio frame");
        require((frame[2] & 0xff) == replay && buffer[2] == (replay ? 0 : 128) && buffer[3] == (replay ? 1000 : 123),
                "replacement audio flag, length or timestamp");
        call("_ZN5movie12AudioDecoder8FinalizeEv", {address(audio)});
    }
    call("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", {address(pool)});
}

void audio(const std::function<void()>& advance_video) {
    // Encode independent six-channel tones. Use the retail configuration shape (identification + setup).
    constexpr int channels = 6, frames = 4096;
    vorbis_info info{};
    vorbis_info_init(&info);
    require(vorbis_encode_init_vbr(&info, channels, 48000, 0.4f) == 0, "Vorbis encoder");
    vorbis_dsp_state dsp{};
    vorbis_block block{};
    vorbis_comment comment{};
    vorbis_comment_init(&comment);
    require(vorbis_analysis_init(&dsp, &info) == 0 && vorbis_block_init(&dsp, &block) == 0, "analysis");
    ogg_packet id{}, metadata{}, setup{};
    require(vorbis_analysis_headerout(&dsp, &comment, &id, &metadata, &setup) == 0, "Vorbis headers");
    std::vector<uint8_t> config(id.packet, id.packet + id.bytes);
    config.insert(config.end(), setup.packet, setup.packet + setup.bytes);
    uint64_t dec[2]{};
    require(call("_ZN5movie12AudioDecoder10InitializeEPvmN2nn5movie13MediaMimeTypeENS_24AudioDecoderOutputFormatENS_14AudioCodecModeE",
                 {address(dec), 0, 0, 0, 0, 0}) == 0, "audio initialization");
    call("_ZN5movie12AudioDecoder9ConfigureEPKN2nn5movie13MediaPropertyEPKvm",
         {address(dec), 0, address(config.data()), config.size()});
    std::array<int16_t, 8192 * channels> pcm{};
    uint64_t buffer[5] = {address(pcm.data()), sizeof(pcm)};
    uint64_t frame[8] = {address(buffer)};
    uint64_t registered[] = {address(frame)};
    call("_ZN5movie12AudioDecoder18RegisterAudioFrameEPPNS_10AudioFrameEi", {address(dec), address(registered), 1});
    call("_ZN5movie12AudioDecoder5StartEv", {address(dec)});
    float** in = vorbis_analysis_buffer(&dsp, frames);
    for (int c = 0; c < channels; ++c)
        for (int f = 0; f < frames; ++f)
            in[c][f] = static_cast<float>(0.25 * std::sin(6.283185307 * (55 + 10 * c) * f / 48000.0));
    vorbis_analysis_wrote(&dsp, frames);
    vorbis_analysis_wrote(&dsp, 0);
    std::array<int, channels> peaks{};
    size_t samples = 0;
    const uint64_t timestamp = advance_video ? 2'000'000'000 : 1000;
    while (vorbis_analysis_blockout(&dsp, &block) == 1) {
        require(vorbis_analysis(&block, nullptr) == 0 && vorbis_bitrate_addblock(&block) == 0, "encode tone");
        ogg_packet packet{};
        while (vorbis_bitrate_flushpacket(&dsp, &packet)) {
            auto bytes = static_cast<uint64_t>(packet.bytes);
            uint64_t input[5] = {address(packet.packet), bytes, bytes, timestamp};
            call("_ZN5movie12AudioDecoder11DecodeAsyncEPKN2nn5movie6BufferE", {address(dec), address(input)});
            if (advance_video) continue;
            uint64_t result = 0;
            int index = -1;
            if (call("_ZN5movie12AudioDecoder17AcquireAudioFrameEPPNS_10AudioFrameEPi",
                     {address(dec), address(&result), address(&index)}) == 0) {
                require(result == address(frame) && buffer[2] <= sizeof(pcm) && buffer[2] % (2 * channels) == 0, "audio frame");
                require(buffer[3] == 1000, "audio timestamp");
                samples += buffer[2] / (2 * channels);
                for (size_t i = 0; i < buffer[2] / 2; ++i)
                    peaks[i % channels] = std::max(peaks[i % channels], std::abs(int(pcm[i])));
                call("_ZN5movie12AudioDecoder17ReleaseAudioFrameEPNS_10AudioFrameE", {address(dec), result});
            }
        }
    }
    if (advance_video) {
        // The old five-second picture must not admit two-second audio on replay.
        // At one second of video the same queued audio must wake without polling.
        uint64_t got = 0;
        auto acquire = [&] {
            return call("_ZN5movie12AudioDecoder17AcquireAudioFrameEPPNS_10AudioFrameEPi",
                        {address(dec), address(&got), 0});
        };
        require(!nxrt::media::adec_test_take_output_signal(address(dec)), "prior film admitted replay audio early");
        require(acquire() != 0 && !got, "replay audio bypassed the lead gate");
        advance_video();
        require(nxrt::media::adec_test_take_output_signal(address(dec)), "replay picture did not wake gated audio");
        require(acquire() == 0 && got == address(frame) && buffer[2] && buffer[3] == timestamp && !(frame[2] & 0xff),
                "replay PCM at the one-second lead boundary");
        call("_ZN5movie12AudioDecoder17ReleaseAudioFrameEPNS_10AudioFrameE", {address(dec), got});
    } else {
        require(samples >= frames && std::all_of(peaks.begin(), peaks.end(), [](int peak) { return peak > 3000; }),
                "six PCM channels with decoded tone");
        std::printf("AV1 48x16 Y=81 U=90 V=240, Vorbis %zu six-channel PCM frames\n", samples);
    }
    call("_ZN5movie12AudioDecoder8FinalizeEv", {address(dec)});
    vorbis_block_clear(&block);
    vorbis_dsp_clear(&dsp);
    vorbis_comment_clear(&comment);
    vorbis_info_clear(&info);
}
}

int main() {
    nxrt::game::Info game{};
    game.id = "xc2";
    game.platform = nxrt::game::Platform::Switch2;
    game.movie_video_decoder = true;
    nxrt::game::set_current(&game);
    require(nxrt::media::install_video_codec_hle(), "nn::codec exports");
    require(nxrt::media::install_audio_decoder_hle(), "movie::AudioDecoder exports");
    video();
    audio();
}
