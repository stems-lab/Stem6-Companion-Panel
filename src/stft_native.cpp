#include "stft_native.h"
#include "../third_party/pocketfft_hdronly.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>

namespace stft {

namespace {
constexpr double kPi = 3.14159265358979323846;

void init_hann_periodic(int n, std::vector<float>& w, std::vector<float>& w_sq) {
    w.resize(n);
    w_sq.resize(n);
    for (int i = 0; i < n; ++i) {
        float v = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * kPi * i / n));
        w[i] = v;
        w_sq[i] = v * v;
    }
}

void reflect_pad_1d(const float* src, int len, int pad_l, int pad_r, std::vector<float>& dst) {
    dst.resize(len + pad_l + pad_r);
    for (int i = 0; i < pad_l; ++i) {
        dst[i] = src[pad_l - i];
    }
    std::memcpy(dst.data() + pad_l, src, static_cast<size_t>(len) * sizeof(float));
    for (int i = 0; i < pad_r; ++i) {
        dst[pad_l + len + i] = src[len - 2 - i];
    }
}
} // namespace

StftProcessor::StftProcessor() {
    init_hann_periodic(DEMUCS_NFFT, win_demucs_, win_demucs_sq_);
    init_hann_periodic(VOCFT_NFFT, win_vocft_, win_vocft_sq_);
    init_hann_periodic(ROF_NFFT, win_rof_, win_rof_sq_);
}

// ---------------- 1. HTDemucs-6s ----------------

void StftProcessor::demucs_stft(const float* mix_interleaved, float* mag_out) {
    constexpr int L = DEMUCS_WIN_LEN;
    constexpr int le = DEMUCS_FRAMES;
    constexpr int pad = (DEMUCS_HOP / 2) * 3;
    constexpr int pad_r = pad + le * DEMUCS_HOP - L;
    constexpr int half = DEMUCS_NFFT / 2;
    constexpr int n_bins = DEMUCS_NFFT / 2 + 1;
    const float inv_sqrt_n = 1.0f / std::sqrt(static_cast<float>(DEMUCS_NFFT));

    std::vector<float> ch_buf(L), p1, p2;
    std::vector<float> frames(static_cast<size_t>(le) * DEMUCS_NFFT);
    std::vector<std::complex<float>> spec(static_cast<size_t>(le) * n_bins);

    pocketfft::shape_t shape_in = { static_cast<size_t>(le), static_cast<size_t>(DEMUCS_NFFT) };
    pocketfft::stride_t stride_in = { static_cast<ptrdiff_t>(DEMUCS_NFFT * sizeof(float)), sizeof(float) };
    pocketfft::stride_t stride_out = { static_cast<ptrdiff_t>(n_bins * sizeof(std::complex<float>)), sizeof(std::complex<float>) };
    pocketfft::shape_t axes = { 1 };

    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < L; ++i) ch_buf[i] = mix_interleaved[i * 2 + c];
        reflect_pad_1d(ch_buf.data(), L, pad, pad_r, p1);
        reflect_pad_1d(p1.data(), static_cast<int>(p1.size()), half, half, p2);

        for (int t = 0; t < le; ++t) {
            const float* src = p2.data() + (t + 2) * DEMUCS_HOP;
            float* dst = frames.data() + static_cast<size_t>(t) * DEMUCS_NFFT;
            for (int k = 0; k < DEMUCS_NFFT; ++k) dst[k] = src[k] * win_demucs_[k];
        }

        pocketfft::r2c(shape_in, stride_in, stride_out, axes, pocketfft::FORWARD,
                       frames.data(), spec.data(), inv_sqrt_n, 1);

        float* out_re = mag_out + static_cast<size_t>(2 * c) * DEMUCS_FREQ_BINS * le;
        float* out_im = mag_out + static_cast<size_t>(2 * c + 1) * DEMUCS_FREQ_BINS * le;
        for (int t = 0; t < le; ++t) {
            const std::complex<float>* row = spec.data() + static_cast<size_t>(t) * n_bins;
            for (int f = 0; f < DEMUCS_FREQ_BINS; ++f) {
                const size_t idx = static_cast<size_t>(f) * le + t;
                out_re[idx] = row[f].real();
                out_im[idx] = row[f].imag();
            }
        }
    }
}

void StftProcessor::demucs_istft_slice(const float* spec_cac, int start_sample, int end_sample, float* out_wave) {
    constexpr int S = 6, C = 2, Fq = DEMUCS_FREQ_BINS, T = DEMUCS_FRAMES;
    constexpr int n_bins = DEMUCS_NFFT / 2 + 1;
    constexpr int pad = (DEMUCS_HOP / 2) * 3;
    constexpr int half = DEMUCS_NFFT / 2;
    const float inv_sqrt_n = 1.0f / std::sqrt(static_cast<float>(DEMUCS_NFFT));

    const int raw_start = half + pad + start_sample;
    const int raw_end = half + pad + end_sample;
    const int f_lo = std::max(0, (raw_start - DEMUCS_NFFT) / DEMUCS_HOP + 1);
    const int f_hi = std::min(T + 4, (raw_end - 1) / DEMUCS_HOP + 1);
    const int n_sub = f_hi - f_lo;
    const int buf_origin = f_lo * DEMUCS_HOP;
    const int buf_len = (n_sub - 1) * DEMUCS_HOP + DEMUCS_NFFT;
    const int s0 = raw_start - buf_origin;
    const int slice_len = end_sample - start_sample;

    std::vector<float> wsum(buf_len, 0.0f);
    for (int k = 0; k < n_sub; ++k) {
        const int pos = k * DEMUCS_HOP;
        for (int i = 0; i < DEMUCS_NFFT; ++i) wsum[pos + i] += win_demucs_sq_[i];
    }
    std::vector<float> inv_wsum(slice_len);
    for (int i = 0; i < slice_len; ++i) inv_wsum[i] = 1.0f / std::max(wsum[s0 + i], 1e-8f);

    const int src_lo = std::max(0, f_lo - 2);
    const int src_hi = std::min(T, f_hi - 2);

    std::vector<std::complex<float>> z_sub(static_cast<size_t>(n_sub) * n_bins);
    std::vector<float> frames_out(static_cast<size_t>(n_sub) * DEMUCS_NFFT);
    std::vector<float> ola(buf_len);

    pocketfft::shape_t shape_out = { static_cast<size_t>(n_sub), static_cast<size_t>(DEMUCS_NFFT) };
    pocketfft::stride_t stride_in = { static_cast<ptrdiff_t>(n_bins * sizeof(std::complex<float>)), sizeof(std::complex<float>) };
    pocketfft::stride_t stride_out = { static_cast<ptrdiff_t>(DEMUCS_NFFT * sizeof(float)), sizeof(float) };
    pocketfft::shape_t axes = { 1 };

    const size_t stem_stride = static_cast<size_t>(4) * Fq * T;
    const size_t ch_stride = static_cast<size_t>(Fq) * T;

    for (int s = 0; s < S; ++s) {
        for (int c = 0; c < C; ++c) {
            std::fill(z_sub.begin(), z_sub.end(), std::complex<float>(0.0f, 0.0f));
            const float* re_ptr = spec_cac + s * stem_stride + (2 * c) * ch_stride;
            const float* im_ptr = spec_cac + s * stem_stride + (2 * c + 1) * ch_stride;

            for (int t = src_lo; t < src_hi; ++t) {
                const int dst_t = (t + 2) - f_lo;
                std::complex<float>* row = z_sub.data() + static_cast<size_t>(dst_t) * n_bins;
                for (int f = 0; f < Fq; ++f) {
                    const size_t idx = static_cast<size_t>(f) * T + t;
                    row[f] = std::complex<float>(re_ptr[idx], im_ptr[idx]);
                }
            }

            pocketfft::c2r(shape_out, stride_in, stride_out, axes, pocketfft::BACKWARD,
                           z_sub.data(), frames_out.data(), inv_sqrt_n, 1);

            std::fill(ola.begin(), ola.end(), 0.0f);
            for (int k = 0; k < n_sub; ++k) {
                const int pos = k * DEMUCS_HOP;
                const float* fr = frames_out.data() + static_cast<size_t>(k) * DEMUCS_NFFT;
                for (int i = 0; i < DEMUCS_NFFT; ++i) ola[pos + i] += fr[i] * win_demucs_[i];
            }

            float* dst = out_wave + (static_cast<size_t>(s) * C + c) * slice_len;
            for (int i = 0; i < slice_len; ++i) dst[i] = ola[s0 + i] * inv_wsum[i];
        }
    }
}

// ---------------- 2. UVR-MDX-NET Voc_FT (NFFT=7680, DIM_F=3072, DIM_T=256) ----------------

void StftProcessor::vocft_stft(const float* mix_interleaved, float* spek_out) {
    constexpr int L = VOCFT_WIN_LEN;
    constexpr int half = VOCFT_NFFT / 2;
    constexpr int n_bins = VOCFT_NFFT / 2 + 1;
    constexpr int T = VOCFT_DIM_T;

    std::vector<float> ch_buf(L), padded;
    std::vector<float> frames(static_cast<size_t>(T) * VOCFT_NFFT);
    std::vector<std::complex<float>> spec(static_cast<size_t>(T) * n_bins);

    pocketfft::shape_t shape_in = { static_cast<size_t>(T), static_cast<size_t>(VOCFT_NFFT) };
    pocketfft::stride_t stride_in = { static_cast<ptrdiff_t>(VOCFT_NFFT * sizeof(float)), sizeof(float) };
    pocketfft::stride_t stride_out = { static_cast<ptrdiff_t>(n_bins * sizeof(std::complex<float>)), sizeof(std::complex<float>) };
    pocketfft::shape_t axes = { 1 };

    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < L; ++i) ch_buf[i] = mix_interleaved[i * 2 + c];
        reflect_pad_1d(ch_buf.data(), L, half, half, padded);

        for (int t = 0; t < T; ++t) {
            const float* src = padded.data() + t * VOCFT_HOP;
            float* dst = frames.data() + static_cast<size_t>(t) * VOCFT_NFFT;
            for (int k = 0; k < VOCFT_NFFT; ++k) dst[k] = src[k] * win_vocft_[k];
        }

        pocketfft::r2c(shape_in, stride_in, stride_out, axes, pocketfft::FORWARD,
                       frames.data(), spec.data(), 1.0f, 1);

        float* out_re = spek_out + static_cast<size_t>(2 * c) * VOCFT_DIM_F * T;
        float* out_im = spek_out + static_cast<size_t>(2 * c + 1) * VOCFT_DIM_F * T;
        for (int t = 0; t < T; ++t) {
            const std::complex<float>* row = spec.data() + static_cast<size_t>(t) * n_bins;
            for (int f = 0; f < 3; ++f) {
                const size_t idx = static_cast<size_t>(f) * T + t;
                out_re[idx] = 0.0f;
                out_im[idx] = 0.0f;
            }
            for (int f = 3; f < VOCFT_DIM_F; ++f) {
                const size_t idx = static_cast<size_t>(f) * T + t;
                out_re[idx] = row[f].real();
                out_im[idx] = row[f].imag();
            }
        }
    }
}

void StftProcessor::vocft_istft_slice(const float* spec_out, int start_sample, int end_sample, float* out_interleaved) {
    constexpr int half = VOCFT_NFFT / 2;
    constexpr int n_bins = VOCFT_NFFT / 2 + 1;
    constexpr int T = VOCFT_DIM_T;
    const float inv_n = 1.0f / static_cast<float>(VOCFT_NFFT);

    const int raw_start = half + start_sample;
    const int raw_end = half + end_sample;
    const int f_lo = std::max(0, (raw_start - VOCFT_NFFT) / VOCFT_HOP + 1);
    const int f_hi = std::min(T, (raw_end - 1) / VOCFT_HOP + 1);
    const int n_sub = f_hi - f_lo;
    const int buf_origin = f_lo * VOCFT_HOP;
    const int buf_len = (n_sub - 1) * VOCFT_HOP + VOCFT_NFFT;
    const int s0 = raw_start - buf_origin;
    const int slice_len = end_sample - start_sample;

    std::vector<float> wsum(buf_len, 0.0f);
    for (int k = 0; k < n_sub; ++k) {
        const int pos = k * VOCFT_HOP;
        for (int i = 0; i < VOCFT_NFFT; ++i) wsum[pos + i] += win_vocft_sq_[i];
    }
    std::vector<float> inv_wsum(slice_len);
    for (int i = 0; i < slice_len; ++i) inv_wsum[i] = 1.0f / std::max(wsum[s0 + i], 1e-8f);

    std::vector<std::complex<float>> z_sub(static_cast<size_t>(n_sub) * n_bins);
    std::vector<float> frames_out(static_cast<size_t>(n_sub) * VOCFT_NFFT);
    std::vector<float> ola(buf_len);

    pocketfft::shape_t shape_out = { static_cast<size_t>(n_sub), static_cast<size_t>(VOCFT_NFFT) };
    pocketfft::stride_t stride_in = { static_cast<ptrdiff_t>(n_bins * sizeof(std::complex<float>)), sizeof(std::complex<float>) };
    pocketfft::stride_t stride_out = { static_cast<ptrdiff_t>(VOCFT_NFFT * sizeof(float)), sizeof(float) };
    pocketfft::shape_t axes = { 1 };

    const size_t ch_stride = static_cast<size_t>(VOCFT_DIM_F) * T;

    for (int c = 0; c < 2; ++c) {
        std::fill(z_sub.begin(), z_sub.end(), std::complex<float>(0.0f, 0.0f));
        const float* re_ptr = spec_out + (2 * c) * ch_stride;
        const float* im_ptr = spec_out + (2 * c + 1) * ch_stride;

        for (int k = 0; k < n_sub; ++k) {
            const int t = f_lo + k;
            std::complex<float>* row = z_sub.data() + static_cast<size_t>(k) * n_bins;
            for (int f = 0; f < VOCFT_DIM_F; ++f) {
                const size_t idx = static_cast<size_t>(f) * T + t;
                row[f] = std::complex<float>(re_ptr[idx], im_ptr[idx]);
            }
        }

        pocketfft::c2r(shape_out, stride_in, stride_out, axes, pocketfft::BACKWARD,
                       z_sub.data(), frames_out.data(), inv_n, 1);

        std::fill(ola.begin(), ola.end(), 0.0f);
        for (int k = 0; k < n_sub; ++k) {
            const int pos = k * VOCFT_HOP;
            const float* fr = frames_out.data() + static_cast<size_t>(k) * VOCFT_NFFT;
            for (int i = 0; i < VOCFT_NFFT; ++i) ola[pos + i] += fr[i] * win_vocft_[i];
        }

        for (int i = 0; i < slice_len; ++i) {
            out_interleaved[i * 2 + c] = ola[s0 + i] * inv_wsum[i];
        }
    }
}

// ---------------- 3. MelBand Roformer (NFFT=2048, HOP=441, T=241) ----------------

void StftProcessor::roformer_stft(const float* mix_interleaved, float* stft_in) {
    constexpr int L = ROF_WIN_LEN;
    constexpr int half = ROF_NFFT / 2;
    constexpr int n_bins = ROF_N_BINS;
    constexpr int T = ROF_T_FRAMES;

    std::vector<float> ch_buf(L), padded;
    std::vector<float> frames(static_cast<size_t>(T) * ROF_NFFT);
    std::vector<std::complex<float>> spec(static_cast<size_t>(T) * n_bins);

    pocketfft::shape_t shape_in = { static_cast<size_t>(T), static_cast<size_t>(ROF_NFFT) };
    pocketfft::stride_t stride_in = { static_cast<ptrdiff_t>(ROF_NFFT * sizeof(float)), sizeof(float) };
    pocketfft::stride_t stride_out = { static_cast<ptrdiff_t>(n_bins * sizeof(std::complex<float>)), sizeof(std::complex<float>) };
    pocketfft::shape_t axes = { 1 };

    // Output layout: (1, 2050, T, 2) where index (f*2 + c, t, re/im)
    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < L; ++i) ch_buf[i] = mix_interleaved[i * 2 + c];
        reflect_pad_1d(ch_buf.data(), L, half, half, padded);

        for (int t = 0; t < T; ++t) {
            const float* src = padded.data() + t * ROF_HOP;
            float* dst = frames.data() + static_cast<size_t>(t) * ROF_NFFT;
            for (int k = 0; k < ROF_NFFT; ++k) dst[k] = src[k] * win_rof_[k];
        }

        pocketfft::r2c(shape_in, stride_in, stride_out, axes, pocketfft::FORWARD,
                       frames.data(), spec.data(), 1.0f, 1);

        for (int t = 0; t < T; ++t) {
            const std::complex<float>* row = spec.data() + static_cast<size_t>(t) * n_bins;
            for (int f = 0; f < n_bins; ++f) {
                const size_t fs = static_cast<size_t>(f) * 2 + c;
                const size_t dst_idx = (fs * T + t) * 2;
                stft_in[dst_idx]     = row[f].real();
                stft_in[dst_idx + 1] = row[f].imag();
            }
        }
    }
}

void StftProcessor::roformer_istft_slice(const float* stft_out, int start_sample, int end_sample, float* out_interleaved) {
    // stft_out layout: (1, 2, 1025, 241, 2)
    constexpr int half = ROF_NFFT / 2;
    constexpr int n_bins = ROF_N_BINS;
    constexpr int T = ROF_T_FRAMES;
    const float inv_n = 1.0f / static_cast<float>(ROF_NFFT);

    const int raw_start = half + start_sample;
    const int raw_end = half + end_sample;
    const int f_lo = std::max(0, (raw_start - ROF_NFFT) / ROF_HOP + 1);
    const int f_hi = std::min(T, (raw_end - 1) / ROF_HOP + 1);
    const int n_sub = f_hi - f_lo;
    const int buf_origin = f_lo * ROF_HOP;
    const int buf_len = (n_sub - 1) * ROF_HOP + ROF_NFFT;
    const int s0 = raw_start - buf_origin;
    const int slice_len = end_sample - start_sample;

    std::vector<float> wsum(buf_len, 0.0f);
    for (int k = 0; k < n_sub; ++k) {
        const int pos = k * ROF_HOP;
        for (int i = 0; i < ROF_NFFT; ++i) wsum[pos + i] += win_rof_sq_[i];
    }
    std::vector<float> inv_wsum(slice_len);
    for (int i = 0; i < slice_len; ++i) inv_wsum[i] = 1.0f / std::max(wsum[s0 + i], 1e-8f);

    std::vector<std::complex<float>> z_sub(static_cast<size_t>(n_sub) * n_bins);
    std::vector<float> frames_out(static_cast<size_t>(n_sub) * ROF_NFFT);
    std::vector<float> ola(buf_len);

    pocketfft::shape_t shape_out = { static_cast<size_t>(n_sub), static_cast<size_t>(ROF_NFFT) };
    pocketfft::stride_t stride_in = { static_cast<ptrdiff_t>(n_bins * sizeof(std::complex<float>)), sizeof(std::complex<float>) };
    pocketfft::stride_t stride_out = { static_cast<ptrdiff_t>(ROF_NFFT * sizeof(float)), sizeof(float) };
    pocketfft::shape_t axes = { 1 };

    const size_t ch_stride = static_cast<size_t>(n_bins) * T * 2;
    for (int c = 0; c < 2; ++c) {
        const float* c_ptr = stft_out + c * ch_stride;
        for (int k = 0; k < n_sub; ++k) {
            const int t = f_lo + k;
            std::complex<float>* row = z_sub.data() + static_cast<size_t>(k) * n_bins;
            for (int f = 0; f < n_bins; ++f) {
                const size_t idx = (static_cast<size_t>(f) * T + t) * 2;
                row[f] = std::complex<float>(c_ptr[idx], c_ptr[idx + 1]);
            }
        }

        pocketfft::c2r(shape_out, stride_in, stride_out, axes, pocketfft::BACKWARD,
                       z_sub.data(), frames_out.data(), inv_n, 1);

        std::fill(ola.begin(), ola.end(), 0.0f);
        for (int k = 0; k < n_sub; ++k) {
            const int pos = k * ROF_HOP;
            const float* fr = frames_out.data() + static_cast<size_t>(k) * ROF_NFFT;
            for (int i = 0; i < ROF_NFFT; ++i) ola[pos + i] += fr[i] * win_rof_[i];
        }

        for (int i = 0; i < slice_len; ++i) {
            out_interleaved[i * 2 + c] = ola[s0 + i] * inv_wsum[i];
        }
    }
}

} // namespace stft
