#pragma once
#include <vector>
#include <cstdint>

namespace stft {

constexpr int SR = 44100;

// 1. HTDemucs-6s (6-stem, 3.9s window)
constexpr int DEMUCS_NFFT      = 4096;
constexpr int DEMUCS_HOP       = 1024;
constexpr int DEMUCS_WIN_LEN   = 171990; // 3.9s
constexpr int DEMUCS_FREQ_BINS = 2048;
constexpr int DEMUCS_FRAMES    = 168;    // ceil(171990 / 1024)

// 2. UVR-MDX-NET Voc_FT (2-stem vocals-specialized)
constexpr int VOCFT_NFFT       = 7680;
constexpr int VOCFT_HOP        = 1024;
constexpr int VOCFT_DIM_F      = 3072;
constexpr int VOCFT_DIM_T      = 256;
constexpr int VOCFT_WIN_LEN    = (VOCFT_DIM_T - 1) * VOCFT_HOP; // 261120 (~5.92s context)
constexpr float VOCFT_COMPENSATE = 1.021f;

// 3. MelBand Roformer (2-stem flagship vocals, 2.40s window)
constexpr int ROF_NFFT         = 2048;
constexpr int ROF_HOP          = 441;
constexpr int ROF_WIN_FRAMES   = 240;
constexpr int ROF_WIN_LEN      = ROF_WIN_FRAMES * ROF_HOP; // 105840 (2.40s)
constexpr int ROF_T_FRAMES     = ROF_WIN_FRAMES + 1;       // 241
constexpr int ROF_N_BINS       = ROF_NFFT / 2 + 1;         // 1025

class StftProcessor {
public:
    StftProcessor();

    // Demucs-6s: mix_interleaved (DEMUCS_WIN_LEN * 2) -> mag_out (4 * 2048 * 168)
    void demucs_stft(const float* mix_interleaved, float* mag_out);
    // Demucs-6s partial iSTFT: spec_cac (6 * 4 * 2048 * 168) -> out_wave (6 * 2 * slice_len) planar
    void demucs_istft_slice(const float* spec_cac, int start_sample, int end_sample, float* out_wave);

    // Voc_FT: mix_interleaved (VOCFT_WIN_LEN * 2) -> spek_out (4 * 3072 * 256)
    void vocft_stft(const float* mix_interleaved, float* spek_out);
    // Voc_FT partial iSTFT: spec_out (4 * 3072 * 256) -> out_interleaved (slice_len * 2)
    void vocft_istft_slice(const float* spec_out, int start_sample, int end_sample, float* out_interleaved);

    // MelBand Roformer: mix_interleaved (ROF_WIN_LEN * 2) -> stft_in (1 * 2050 * 241 * 2)
    void roformer_stft(const float* mix_interleaved, float* stft_in);
    // MelBand Roformer partial iSTFT: stft_out (1 * 2 * 1025 * 241 * 2) -> out_interleaved (slice_len * 2)
    void roformer_istft_slice(const float* stft_out, int start_sample, int end_sample, float* out_interleaved);

private:
    std::vector<float> win_demucs_;
    std::vector<float> win_demucs_sq_;
    std::vector<float> win_vocft_;
    std::vector<float> win_vocft_sq_;
    std::vector<float> win_rof_;
    std::vector<float> win_rof_sq_;
};

} // namespace stft
