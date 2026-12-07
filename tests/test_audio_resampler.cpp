#include <opus.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

void resample_512_to_480(const float* in_512_lr, float& prev_l, float& prev_r, float* out_480_lr) {
    constexpr double step = 512.0 / 480.0;
    for (int i = 0; i < 480; ++i) {
        double src = (static_cast<double>(i) + 0.5) * step - 0.5;
        int idx0 = static_cast<int>(std::floor(src));
        float frac = static_cast<float>(src - static_cast<double>(idx0));
        float l0 = (idx0 < 0) ? prev_l : in_512_lr[std::min(idx0, 511) * 2 + 0];
        float r0 = (idx0 < 0) ? prev_r : in_512_lr[std::min(idx0, 511) * 2 + 1];
        int idx1 = std::clamp(idx0 + 1, 0, 511);
        out_480_lr[i * 2 + 0] = l0 + (in_512_lr[idx1 * 2 + 0] - l0) * frac;
        out_480_lr[i * 2 + 1] = r0 + (in_512_lr[idx1 * 2 + 1] - r0) * frac;
    }
    prev_l = in_512_lr[511 * 2 + 0];
    prev_r = in_512_lr[511 * 2 + 1];
}

void verify_opus_cbr(int bitrate, int expected_bytes) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_CELT, &err);
    assert(enc && err == OPUS_OK);
    opus_encoder_ctl(enc, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));

    OpusDecoder* dec = opus_decoder_create(48000, 2, &err);
    assert(dec && err == OPUS_OK);

    float prev_l = 0.0f, prev_r = 0.0f;
    std::vector<float> in512(512 * 2);
    std::vector<float> out480(480 * 2);
    std::vector<uint8_t> pkt(static_cast<size_t>(expected_bytes));
    std::vector<float> decoded(480 * 2);

    double total_energy = 0.0;
    double max_step_jump = 0.0;
    float prev_dec = 0.0f;

    for (int blk = 0; blk < 20; ++blk) {
        for (int i = 0; i < 512; ++i) {
            double idx = blk * 512 + i;
            float s = static_cast<float>(0.5 * std::sin(6.283185307179586 * 440.0 * idx / 48000.0));
            in512[i * 2 + 0] = s;
            in512[i * 2 + 1] = s;
        }
        resample_512_to_480(in512.data(), prev_l, prev_r, out480.data());
        int nb = opus_encode_float(enc, out480.data(), 480, pkt.data(), expected_bytes);
        assert(nb == expected_bytes);
        int ns = opus_decode_float(dec, pkt.data(), nb, decoded.data(), 480, 0);
        assert(ns == 480);
        if (blk >= 3) {
            for (int i = 0; i < 480; ++i) {
                float v = decoded[i * 2];
                total_energy += v * v;
                if (blk > 3 || i > 0) {
                    max_step_jump = std::max(max_step_jump, static_cast<double>(std::fabs(v - prev_dec)));
                }
                prev_dec = v;
            }
        }
    }

    double rms = std::sqrt(total_energy / (17 * 480));
    assert(rms > 0.30 && rms < 0.45);
    assert(max_step_jump < 0.12); // continuous sine -> no boundary clicks!

    opus_encoder_destroy(enc);
    opus_decoder_destroy(dec);
    std::printf("PASS: Opus CBR %d bps (%dB/frame): rms=%.3f maxJump=%.4f\n", bitrate, expected_bytes, rms, max_step_jump);
}

} // namespace

int main() {
    verify_opus_cbr(160000, 200);
    verify_opus_cbr(48000, 60);
    return 0;
}
