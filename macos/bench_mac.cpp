// Apple Silicon (macOS arm64) ONNX Runtime Benchmark & Numerical Accuracy Verifier
// Compares CPU vs CoreML (ALL / CPUAndGPU) across all 3 Edition 2 models:
//   1. UVR-MDX-NET Voc_FT (FP16)
//   2. HTDemucs-6s 3.9s (WFP16)
//   3. MelBand Roformer 2.4s (WFP16)

#include "../src/stft_native.h"
#include "onnxruntime_c_api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <sys/resource.h>
#include <sys/sysctl.h>
static double peak_rss_mb() {
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
}
static std::string cpu_brand() {
    char buf[256] = {};
    size_t sz = sizeof(buf);
    if (sysctlbyname("machdep.cpu.brand_string", buf, &sz, nullptr, 0) == 0 && buf[0]) return buf;
    return "Apple Silicon";
}
#else
static double peak_rss_mb() { return 0.0; }
static std::string cpu_brand() { return "Unknown"; }
#endif

static bool check_st(const OrtApi* api, OrtStatus* st, const char* ctx) {
    if (!st) return true;
    std::fprintf(stderr, "  [ORT ERROR] %s: %s\n", ctx, api->GetErrorMessage(st));
    api->ReleaseStatus(st);
    return false;
}

static double calc_snr_db(const std::vector<float>& ref, const std::vector<float>& test) {
    if (ref.size() != test.size() || ref.empty()) return -999.0;
    double sig = 0.0, err = 0.0;
    for (size_t i = 0; i < ref.size(); ++i) {
        double r = ref[i];
        double d = test[i] - r;
        sig += r * r;
        err += d * d;
    }
    if (sig < 1e-12) return 0.0;
    if (err < 1e-18) return 140.0;
    return 10.0 * std::log10(sig / err);
}

static double calc_rms(const std::vector<float>& v) {
    if (v.empty()) return 0.0;
    double s = 0.0;
    for (float x : v) s += static_cast<double>(x) * x;
    return std::sqrt(s / static_cast<double>(v.size()));
}

// Rich deterministic synthetic stereo music (vocal harmonics + piano chords + bass + percussive clicks)
static std::vector<float> make_test_audio(int samples) {
    std::vector<float> out(static_cast<size_t>(samples) * 2);
    constexpr double kTwoPi = 6.28318530717958647692;
    for (int i = 0; i < samples; ++i) {
        double t = static_cast<double>(i) / stft::SR;
        // Simulated vocal melody (vibrato 260-440Hz + harmonics)
        double vib = 1.0 + 0.015 * std::sin(kTwoPi * 5.5 * t);
        double f0 = (std::fmod(t, 1.2) < 0.6 ? 330.0 : 392.0) * vib;
        double env = 0.5 + 0.5 * std::sin(kTwoPi * 0.8 * t);
        double vox = env * (0.28 * std::sin(kTwoPi * f0 * t) +
                            0.18 * std::sin(kTwoPi * 2.0 * f0 * t) +
                            0.10 * std::sin(kTwoPi * 3.0 * f0 * t));
        // Bass + stereo chord pad
        double bass = 0.22 * std::sin(kTwoPi * 82.4 * t);
        double padL = 0.14 * std::sin(kTwoPi * 220.0 * t) + 0.10 * std::sin(kTwoPi * 523.25 * t);
        double padR = 0.14 * std::sin(kTwoPi * 220.0 * t + 0.7) + 0.10 * std::sin(kTwoPi * 659.25 * t);
        // Hi-hat/kick pulse every 0.5s
        double beat = std::fmod(t, 0.5);
        double kick = (beat < 0.08) ? 0.25 * std::exp(-beat * 35.0) * std::sin(kTwoPi * 60.0 * beat) : 0.0;
        out[i * 2]     = static_cast<float>(std::clamp(vox + bass + padL + kick, -0.95, 0.95));
        out[i * 2 + 1] = static_cast<float>(std::clamp(vox * 0.95 + bass + padR + kick, -0.95, 0.95));
    }
    return out;
}

enum class EpKind { Cpu4T, CoreMLAll, CoreMLCpuGpu };

static const char* ep_name(EpKind k) {
    switch (k) {
        case EpKind::Cpu4T:        return "CPU-4T";
        case EpKind::CoreMLAll:    return "CoreML-ALL";
        case EpKind::CoreMLCpuGpu: return "CoreML-GPU";
    }
    return "?";
}

struct BenchResult {
    bool ok = false;
    double load_s = 0.0;
    double med_ms = 0.0;
    double stft_ms = 0.0;
    double rms = 0.0;
    std::vector<float> wave;
};

static OrtSession* create_session(const OrtApi* api, OrtEnv* env, const std::string& path,
                                  EpKind ep, double& load_s) {
    OrtSessionOptions* opts = nullptr;
    if (!check_st(api, api->CreateSessionOptions(&opts), "CreateSessionOptions")) return nullptr;
    api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
    api->EnableMemPattern(opts);
    api->EnableCpuMemArena(opts);
    api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
    api->SetIntraOpNumThreads(opts, 4);
    api->SetInterOpNumThreads(opts, 1);

    if (ep != EpKind::Cpu4T) {
        const char* keys[] = {"ModelFormat", "MLComputeUnits", "RequireStaticInputShapes"};
        const char* vals[] = {"MLProgram", (ep == EpKind::CoreMLAll ? "ALL" : "CPUAndGPU"), "1"};
        OrtStatus* st = api->SessionOptionsAppendExecutionProvider(opts, "CoreML", keys, vals, 3);
        if (st) {
            std::fprintf(stderr, "  [WARN] Append CoreML(%s) failed: %s\n", ep_name(ep), api->GetErrorMessage(st));
            api->ReleaseStatus(st);
            api->ReleaseSessionOptions(opts);
            return nullptr;
        }
    }

    auto t0 = std::chrono::steady_clock::now();
    OrtSession* sess = nullptr;
    OrtStatus* st = api->CreateSession(env, path.c_str(), opts, &sess);
    auto t1 = std::chrono::steady_clock::now();
    api->ReleaseSessionOptions(opts);
    load_s = std::chrono::duration<double>(t1 - t0).count();
    if (!check_st(api, st, "CreateSession")) return nullptr;
    return sess;
}

static BenchResult bench_vocft(const OrtApi* api, OrtEnv* env, OrtMemoryInfo* mem,
                               stft::StftProcessor& stft_proc, const std::string& model_path,
                               const std::vector<float>& audio, EpKind ep) {
    BenchResult r;
    OrtSession* sess = create_session(api, env, model_path, ep, r.load_s);
    if (!sess) return r;

    constexpr int L = stft::VOCFT_WIN_LEN;
    constexpr int slice_len = 44100 / 2; // 500ms slice
    constexpr int s0 = L - 4410 - slice_len;
    constexpr int s1 = L - 4410;

    std::vector<float> mag(static_cast<size_t>(4) * stft::VOCFT_DIM_F * stft::VOCFT_DIM_T);
    std::vector<float> out_wav(static_cast<size_t>(slice_len) * 2);
    int64_t shape[4] = {1, 4, stft::VOCFT_DIM_F, stft::VOCFT_DIM_T};
    const char* in_names[] = {"input"};
    const char* out_names[] = {"output"};

    std::vector<double> times;
    for (int it = 0; it < 4; ++it) {
        auto t0 = std::chrono::steady_clock::now();
        stft_proc.vocft_stft(audio.data(), mag.data());
        auto ts1 = std::chrono::steady_clock::now();

        OrtValue* in_t = nullptr;
        api->CreateTensorWithDataAsOrtValue(mem, mag.data(), mag.size() * sizeof(float),
                                            shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
        OrtValue* out_t = nullptr;
        bool ok = check_st(api, api->Run(sess, nullptr, in_names, &in_t, 1, out_names, 1, &out_t), "VocFT Run");
        api->ReleaseValue(in_t);
        if (!ok) { api->ReleaseSession(sess); return r; }

        float* out_ptr = nullptr;
        api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&out_ptr));
        auto ts2 = std::chrono::steady_clock::now();
        stft_proc.vocft_istft_slice(out_ptr, s0, s1, out_wav.data());
        api->ReleaseValue(out_t);
        auto t1 = std::chrono::steady_clock::now();

        if (it >= 1) {
            times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
            r.stft_ms = std::chrono::duration<double, std::milli>((ts1 - t0) + (t1 - ts2)).count();
        }
    }
    api->ReleaseSession(sess);
    std::sort(times.begin(), times.end());
    r.med_ms = times[times.size() / 2];
    r.rms = calc_rms(out_wav);
    r.wave = std::move(out_wav);
    r.ok = true;
    return r;
}

static BenchResult bench_demucs(const OrtApi* api, OrtEnv* env, OrtMemoryInfo* mem,
                                stft::StftProcessor& stft_proc, const std::string& model_path,
                                const std::vector<float>& audio, EpKind ep) {
    BenchResult r;
    OrtSession* sess = create_session(api, env, model_path, ep, r.load_s);
    if (!sess) return r;

    constexpr int L = stft::DEMUCS_WIN_LEN;
    constexpr int slice_len = 44100 / 2;
    constexpr int s0 = L - 4410 - slice_len;
    constexpr int s1 = L - 4410;

    std::vector<float> mix_planar(static_cast<size_t>(2) * L);
    for (int i = 0; i < L; ++i) {
        mix_planar[i]     = audio[i * 2];
        mix_planar[L + i] = audio[i * 2 + 1];
    }
    std::vector<float> mag(static_cast<size_t>(4) * stft::DEMUCS_FREQ_BINS * stft::DEMUCS_FRAMES);
    std::vector<float> spec_wav(static_cast<size_t>(6) * 2 * slice_len);
    std::vector<float> out_all(static_cast<size_t>(6) * 2 * slice_len);

    int64_t sh_mix[3] = {1, 2, L};
    int64_t sh_mag[4] = {1, 4, stft::DEMUCS_FREQ_BINS, stft::DEMUCS_FRAMES};
    const char* in_names[] = {"mix", "mag"};
    const char* out_names[] = {"out_spec", "out_time"};

    std::vector<double> times;
    for (int it = 0; it < 4; ++it) {
        auto t0 = std::chrono::steady_clock::now();
        stft_proc.demucs_stft(audio.data(), mag.data());
        auto ts1 = std::chrono::steady_clock::now();

        OrtValue *in_mix = nullptr, *in_mag = nullptr;
        api->CreateTensorWithDataAsOrtValue(mem, mix_planar.data(), mix_planar.size() * sizeof(float),
                                            sh_mix, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mix);
        api->CreateTensorWithDataAsOrtValue(mem, mag.data(), mag.size() * sizeof(float),
                                            sh_mag, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mag);
        OrtValue* ins[2] = {in_mix, in_mag};
        OrtValue* outs[2] = {nullptr, nullptr};
        bool ok = check_st(api, api->Run(sess, nullptr, in_names, ins, 2, out_names, 2, outs), "Demucs Run");
        api->ReleaseValue(in_mix);
        api->ReleaseValue(in_mag);
        if (!ok) { api->ReleaseSession(sess); return r; }

        float *spec_ptr = nullptr, *time_ptr = nullptr;
        api->GetTensorMutableData(outs[0], reinterpret_cast<void**>(&spec_ptr));
        api->GetTensorMutableData(outs[1], reinterpret_cast<void**>(&time_ptr));
        auto ts2 = std::chrono::steady_clock::now();
        stft_proc.demucs_istft_slice(spec_ptr, s0, s1, spec_wav.data());
        for (int s = 0; s < 6; ++s) {
            for (int c = 0; c < 2; ++c) {
                const float* sp = spec_wav.data() + (static_cast<size_t>(s) * 2 + c) * slice_len;
                const float* tm = time_ptr + (static_cast<size_t>(s) * 2 + c) * L + s0;
                float* dst = out_all.data() + (static_cast<size_t>(s) * 2 + c) * slice_len;
                for (int i = 0; i < slice_len; ++i) dst[i] = sp[i] + tm[i];
            }
        }
        api->ReleaseValue(outs[0]);
        api->ReleaseValue(outs[1]);
        auto t1 = std::chrono::steady_clock::now();

        if (it >= 1) {
            times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
            r.stft_ms = std::chrono::duration<double, std::milli>((ts1 - t0) + (t1 - ts2)).count();
        }
    }
    api->ReleaseSession(sess);
    std::sort(times.begin(), times.end());
    r.med_ms = times[times.size() / 2];
    r.rms = calc_rms(out_all);
    r.wave = std::move(out_all);
    r.ok = true;
    return r;
}

static BenchResult bench_roformer(const OrtApi* api, OrtEnv* env, OrtMemoryInfo* mem,
                                  stft::StftProcessor& stft_proc, const std::string& model_path,
                                  const std::vector<float>& audio, EpKind ep) {
    BenchResult r;
    OrtSession* sess = create_session(api, env, model_path, ep, r.load_s);
    if (!sess) return r;

    constexpr int L = stft::ROF_WIN_LEN;
    constexpr int slice_len = 44100; // 1.0s hop slice
    constexpr int s0 = L - 11025 - slice_len;
    constexpr int s1 = L - 11025;

    std::vector<float> stft_in(static_cast<size_t>(stft::ROF_N_BINS) * 2 * stft::ROF_T_FRAMES * 2);
    std::vector<float> out_wav(static_cast<size_t>(slice_len) * 2);
    int64_t shape[4] = {1, stft::ROF_N_BINS * 2, stft::ROF_T_FRAMES, 2};
    const char* in_names[] = {"stft_in"};
    const char* out_names[] = {"stft_out"};

    std::vector<double> times;
    for (int it = 0; it < 4; ++it) {
        auto t0 = std::chrono::steady_clock::now();
        stft_proc.roformer_stft(audio.data(), stft_in.data());
        auto ts1 = std::chrono::steady_clock::now();

        OrtValue* in_t = nullptr;
        api->CreateTensorWithDataAsOrtValue(mem, stft_in.data(), stft_in.size() * sizeof(float),
                                            shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
        OrtValue* out_t = nullptr;
        bool ok = check_st(api, api->Run(sess, nullptr, in_names, &in_t, 1, out_names, 1, &out_t), "Roformer Run");
        api->ReleaseValue(in_t);
        if (!ok) { api->ReleaseSession(sess); return r; }

        float* out_ptr = nullptr;
        api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&out_ptr));
        auto ts2 = std::chrono::steady_clock::now();
        stft_proc.roformer_istft_slice(out_ptr, s0, s1, out_wav.data());
        api->ReleaseValue(out_t);
        auto t1 = std::chrono::steady_clock::now();

        if (it >= 1) {
            times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
            r.stft_ms = std::chrono::duration<double, std::milli>((ts1 - t0) + (t1 - ts2)).count();
        }
    }
    api->ReleaseSession(sess);
    std::sort(times.begin(), times.end());
    r.med_ms = times[times.size() / 2];
    r.rms = calc_rms(out_wav);
    r.wave = std::move(out_wav);
    r.ok = true;
    return r;
}

int main(int argc, char** argv) {
    std::string model_dir = (argc >= 2) ? argv[1] : "./models";
    std::printf("=== macOS Apple Silicon Edition 2 Benchmark ===\n");
    std::printf("Hardware: %s | Model dir: %s\n", cpu_brand().c_str(), model_dir.c_str());

    const OrtApi* api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!api) {
        std::fprintf(stderr, "Failed to get ORT API v%d\n", ORT_API_VERSION);
        return 1;
    }
    OrtEnv* env = nullptr;
    OrtMemoryInfo* mem = nullptr;
    if (!check_st(api, api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "stem6_mac_bench", &env), "CreateEnv")) return 1;
    if (!check_st(api, api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem), "CreateCpuMemoryInfo")) return 1;

    stft::StftProcessor stft_proc;
    std::vector<float> audio = make_test_audio(stft::VOCFT_WIN_LEN);
    const EpKind eps[] = {EpKind::Cpu4T, EpKind::CoreMLAll, EpKind::CoreMLCpuGpu};

    // 1. Voc_FT (hop = 300ms fast)
    std::printf("\n--- [1/3] UVR-MDX-NET Voc_FT (FP16, hop=300ms) ---\n");
    std::vector<float> ref_vocft;
    for (auto ep : eps) {
        auto r = bench_vocft(api, env, mem, stft_proc, model_dir + "/mdx_voc_ft_fp16.onnx", audio, ep);
        if (!r.ok) { std::printf("  %-11s | FAILED\n", ep_name(ep)); continue; }
        if (ep == EpKind::Cpu4T) ref_vocft = r.wave;
        double snr = (ep == EpKind::Cpu4T) ? 999.0 : calc_snr_db(ref_vocft, r.wave);
        std::printf("  %-11s | load=%4.2fs | med=%6.1fms (stft=%4.1fms) | RTF@300ms=%.3f | rms=%.4f | SNR=%.1fdB\n",
                    ep_name(ep), r.load_s, r.med_ms, r.stft_ms, r.med_ms / 300.0, r.rms, snr);
    }

    // 2. HTDemucs-6s (hop = 500ms)
    std::printf("\n--- [2/3] HTDemucs-6s 3.9s (WFP16, hop=500ms) ---\n");
    std::vector<float> ref_demucs;
    for (auto ep : eps) {
        auto r = bench_demucs(api, env, mem, stft_proc, model_dir + "/htdemucs_6s_3.9s_wfp16.onnx", audio, ep);
        if (!r.ok) { std::printf("  %-11s | FAILED\n", ep_name(ep)); continue; }
        if (ep == EpKind::Cpu4T) ref_demucs = r.wave;
        double snr = (ep == EpKind::Cpu4T) ? 999.0 : calc_snr_db(ref_demucs, r.wave);
        std::printf("  %-11s | load=%4.2fs | med=%6.1fms (stft=%4.1fms) | RTF@500ms=%.3f | rms=%.4f | SNR=%.1fdB\n",
                    ep_name(ep), r.load_s, r.med_ms, r.stft_ms, r.med_ms / 500.0, r.rms, snr);
    }

    // 3. MelBand Roformer (hop = 1000ms)
    std::printf("\n--- [3/3] MelBand Roformer 2.4s (WFP16, hop=1000ms) ---\n");
    std::vector<float> ref_rof;
    for (auto ep : eps) {
        auto r = bench_roformer(api, env, mem, stft_proc, model_dir + "/roformer_vocals_wfp16.onnx", audio, ep);
        if (!r.ok) { std::printf("  %-11s | FAILED\n", ep_name(ep)); continue; }
        if (ep == EpKind::Cpu4T) ref_rof = r.wave;
        double snr = (ep == EpKind::Cpu4T) ? 999.0 : calc_snr_db(ref_rof, r.wave);
        std::printf("  %-11s | load=%4.2fs | med=%6.1fms (stft=%4.1fms) | RTF@1000ms=%.3f | rms=%.4f | SNR=%.1fdB\n",
                    ep_name(ep), r.load_s, r.med_ms, r.stft_ms, r.med_ms / 1000.0, r.rms, snr);
    }

    std::printf("\nPeak RSS: %.1f MB\nMACOS_M1_BENCHMARK_DONE\n", peak_rss_mb());
    api->ReleaseMemoryInfo(mem);
    api->ReleaseEnv(env);
    return 0;
}
