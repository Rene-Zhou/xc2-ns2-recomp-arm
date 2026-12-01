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
#include <initializer_list>
#include <thread>
#include <vector>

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

void video() {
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
    require(call("_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj",
                 {address(pool), 0, 0, address(preference), 1}) == 0, "image pool");
    require(call("_ZN2nn5codec34InitializeAv1DecoderByRemoteMemoryEPNS0_14Av1DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE",
                 {address(dec), 0, width, height}) == 0, "AV1 initialization");
    require(call("_ZN2nn5codec24RegisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj",
                 {address(dec), 0, address(pool), 0}) == 0, "register pool image");
    require(call("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)}) == 0, "AV1 start");
    const char* submit = "_ZN2nn5codec27SubmitAv1DecoderInputBufferEPmPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb";
    require(call(submit, {address(&submitted), address(dec), address(packet), sizeof(packet), 42000, 0}) == 0, "AV1 packet");
    require(call(submit, {address(&submitted), address(dec), 0, 0, 42000, 1}) == 0, "AV1 drain");
    uint32_t index = ~0u;
    require(call("_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Av1DecoderTypeE",
                 {address(&index), address(fence), address(dec)}) == 0 && index == 0, "acquire picture");
    uint16_t w = 0, h = 0;
    int64_t pts = -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (call("_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Av1DecoderTypeEj",
                {address(&w), address(&h), 0, 0, address(&pts), 0, address(dec), index})) {
        require(std::chrono::steady_clock::now() < deadline, "timed out waiting for decoded picture");
        std::this_thread::yield();
    }
    require(w == width && h == height && pts == 42000, "AV1 dimensions and timestamp");
    std::array<uint8_t, width * height> y{};
    std::array<uint8_t, width * height / 2> uv{};
    uint64_t stack[] = {y.size(), address(uv.data()), width, uv.size()};
    require(call("_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjttttPvmmS4_mm",
                 {address(pool), index, 0, 0, width, height, address(y.data()), width}, address(stack)) == 0, "read NV12");
    require(std::all_of(y.begin(), y.end(), [](uint8_t luma) { return luma == 81; }), "NV12 luma");
    for (size_t i = 0; i < uv.size(); i += 2)
        require(uv[i] == 90 && uv[i + 1] == 240, "NV12 chroma interleave");
    call("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {address(dec)});
    call("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", {address(pool)});
}

void audio() {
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
    while (vorbis_analysis_blockout(&dsp, &block) == 1) {
        require(vorbis_analysis(&block, nullptr) == 0 && vorbis_bitrate_addblock(&block) == 0, "encode tone");
        ogg_packet packet{};
        while (vorbis_bitrate_flushpacket(&dsp, &packet)) {
            auto bytes = static_cast<uint64_t>(packet.bytes);
            uint64_t input[5] = {address(packet.packet), bytes, bytes, 1000};
            call("_ZN5movie12AudioDecoder11DecodeAsyncEPKN2nn5movie6BufferE", {address(dec), address(input)});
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
    require(samples >= frames && std::all_of(peaks.begin(), peaks.end(), [](int peak) { return peak > 3000; }),
            "six PCM channels with decoded tone");
    call("_ZN5movie12AudioDecoder8FinalizeEv", {address(dec)});
    vorbis_block_clear(&block);
    vorbis_dsp_clear(&dsp);
    vorbis_comment_clear(&comment);
    vorbis_info_clear(&info);
    std::printf("AV1 48x16 Y=81 U=90 V=240, Vorbis %zu six-channel PCM frames\n", samples);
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
