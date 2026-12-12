// Apple Silicon (macOS arm64) ONNX Runtime Benchmark & Numerical Accuracy Verifier
// Usage: ./bench_mac <model_dir> <model: vocft|demucs|roformer> <ep: cpu|coreml_mlp_all|coreml_mlp_gpu|coreml_nn_gpu> [ref_out.bin]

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
#else
static double peak_rss_mb() { return 0.0; }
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
        double r = ref[i], d = test[i] - r;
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

static void save_bin(const std::string& p, const std::vector<float>& v) {
    if (FILE* f = std::fopen(p.c_str(), "wb")) {
        std::fwrite(v.data(), sizeof(float), v.size(), f);
        std::fclose(f);
    }
}

static bool load_bin(const std::string& p, std::vector<float>& v, size_t n) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    v.resize(n);
    size_t got = std::fread(v.data(), sizeof(float), n, f);
    std::fclose(f);
    return got == n;
}

static std::vector<float> make_test_audio(int samples) {
    std::vector<float> out(static_cast<size_t>(samples) * 2);
    constexpr double kTwoPi = 6.28318530717958647692;
    for (int i = 0; i < samples; ++i) {
        double t = static_cast<double>(i) / stft::SR;
        double vib = 1.0 + 0.015 * std::sin(kTwoPi * 5.5 * t);
        double f0 = (std::fmod(t, 1.2) < 0.6 ? 330.0 : 392.0) * vib;
        double env = 0.5 + 0.5 * std::sin(kTwoPi * 0.8 * t);
        double vox = env * (0.28 * std::sin(kTwoPi * f0 * t) +
                            0.18 * std::sin(kTwoPi * 2.0 * f0 * t) +
                            0.10 * std::sin(kTwoPi * 3.0 * f0 * t));
        double bass = 0.22 * std::sin(kTwoPi * 82.4 * t);
        double padL = 0.14 * std::sin(kTwoPi * 220.0 * t) + 0.10 * std::sin(kTwoPi * 523.25 * t);
        double padR = 0.14 * std::sin(kTwoPi * 220.0 * t + 0.7) + 0.10 * std::sin(kTwoPi * 659.25 * t);
        double beat = std::fmod(t, 0.5);
        double kick = (beat < 0.08) ? 0.25 * std::exp(-beat * 35.0) * std::sin(kTwoPi * 60.0 * beat) : 0.0;
        out[i * 2]     = static_cast<float>(std::clamp(vox + bass + padL + kick, -0.95, 0.95));
        out[i * 2 + 1] = static_cast<float>(std::clamp(vox * 0.95 + bass + padR + kick, -0.95, 0.95));
    }
    return out;
}

static OrtSession* create_session(const OrtApi* api, OrtEnv* env, const std::string& path,
                                  const std::string& ep, double& load_s) {
    OrtSessionOptions* opts = nullptr;
    if (!check_st(api, api->CreateSessionOptions(&opts), "CreateSessionOptions")) return nullptr;
    api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
    api->EnableMemPattern(opts);
    api->EnableCpuMemArena(opts);
    api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
    api->SetIntraOpNumThreads(opts, 4);
    api->SetInterOpNumThreads(opts, 1);

    if (ep != "cpu") {
        const char* fmt = (ep == "coreml_nn_gpu") ? "NeuralNetwork" : "MLProgram";
        const char* cu  = (ep == "coreml_mlp_all") ? "ALL" : "CPUAndGPU";
        const char* keys[] = {"ModelFormat", "MLComputeUnits", "RequireStaticInputShapes"};
        const char* vals[] = {fmt, cu, "1"};
        OrtStatus* st = api->SessionOptionsAppendExecutionProvider(opts, "CoreML", keys, vals, 3);
        if (st) {
            std::printf("  [SKIP] Append CoreML(%s) failed: %s\n", ep.c_str(), api->GetErrorMessage(st));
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

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc < 4) {
        std::printf("Usage: bench_mac <model_dir> <vocft|demucs|roformer> <cpu|coreml_mlp_all|coreml_mlp_gpu|coreml_nn_gpu> [ref.bin]\n");
        return 1;
    }
    std::string model_dir = argv[1];
    std::string model = argv[2];
    std::string ep = argv[3];
    std::string ref_file = (argc >= 5) ? argv[4] : "";

    const OrtApi* api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    OrtEnv* env = nullptr;
    OrtMemoryInfo* mem = nullptr;
    if (!check_st(api, api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "stem6_mac_bench", &env), "CreateEnv")) return 1;
    if (!check_st(api, api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem), "CreateCpuMemoryInfo")) return 1;

    std::string path;
    double hop_ms = 500.0;
    if (model == "vocft") { path = model_dir + "/mdx_voc_ft_fp16.onnx"; hop_ms = 300.0; }
    else if (model == "demucs") { path = model_dir + "/htdemucs_6s_3.9s_wfp16.onnx"; hop_ms = 500.0; }
    else { path = model_dir + "/roformer_vocals_wfp16.onnx"; hop_ms = 1000.0; }

    double load_s = 0.0;
    OrtSession* sess = create_session(api, env, path, ep, load_s);
    if (!sess) return 2;

    stft::StftProcessor stft_proc;
    std::vector<float> audio = make_test_audio(stft::VOCFT_WIN_LEN);
    std::vector<float> out_wav;
    double run_ms = 0.0, stft_ms = 0.0;

    if (model == "vocft") {
        constexpr int L = stft::VOCFT_WIN_LEN, slice_len = 22050;
        constexpr int s0 = L - 4410 - slice_len, s1 = L - 4410;
        std::vector<float> mag(static_cast<size_t>(4) * stft::VOCFT_DIM_F * stft::VOCFT_DIM_T);
        out_wav.resize(static_cast<size_t>(slice_len) * 2);
        int64_t shape[4] = {1, 4, stft::VOCFT_DIM_F, stft::VOCFT_DIM_T};
        const char* in_n[] = {"input"}; const char* out_n[] = {"output"};
        for (int it = 0; it < 2; ++it) {
            auto t0 = std::chrono::steady_clock::now();
            stft_proc.vocft_stft(audio.data(), mag.data());
            auto ts1 = std::chrono::steady_clock::now();
            OrtValue *in_t = nullptr, *out_t = nullptr;
            api->CreateTensorWithDataAsOrtValue(mem, mag.data(), mag.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
            bool ok = check_st(api, api->Run(sess, nullptr, in_n, &in_t, 1, out_n, 1, &out_t), "VocFT Run");
            api->ReleaseValue(in_t);
            if (!ok) return 3;
            float* ptr = nullptr;
            api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&ptr));
            auto ts2 = std::chrono::steady_clock::now();
            stft_proc.vocft_istft_slice(ptr, s0, s1, out_wav.data());
            api->ReleaseValue(out_t);
            auto t1 = std::chrono::steady_clock::now();
            run_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            stft_ms = std::chrono::duration<double, std::milli>((ts1 - t0) + (t1 - ts2)).count();
        }
    } else if (model == "demucs") {
        constexpr int L = stft::DEMUCS_WIN_LEN, slice_len = 22050;
        constexpr int s0 = L - 4410 - slice_len, s1 = L - 4410;
        std::vector<float> mix_p(static_cast<size_t>(2) * L);
        for (int i = 0; i < L; ++i) { mix_p[i] = audio[i * 2]; mix_p[L + i] = audio[i * 2 + 1]; }
        std::vector<float> mag(static_cast<size_t>(4) * stft::DEMUCS_FREQ_BINS * stft::DEMUCS_FRAMES);
        std::vector<float> spw(static_cast<size_t>(6) * 2 * slice_len);
        out_wav.resize(static_cast<size_t>(6) * 2 * slice_len);
        int64_t sh_mix[3] = {1, 2, L};
        int64_t sh_mag[4] = {1, 4, stft::DEMUCS_FREQ_BINS, stft::DEMUCS_FRAMES};
        const char* in_n[] = {"mix", "mag"}; const char* out_n[] = {"out_spec", "out_time"};
        for (int it = 0; it < 2; ++it) {
            auto t0 = std::chrono::steady_clock::now();
            stft_proc.demucs_stft(audio.data(), mag.data());
            auto ts1 = std::chrono::steady_clock::now();
            OrtValue *in_mix = nullptr, *in_mag = nullptr;
            api->CreateTensorWithDataAsOrtValue(mem, mix_p.data(), mix_p.size() * sizeof(float), sh_mix, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mix);
            api->CreateTensorWithDataAsOrtValue(mem, mag.data(), mag.size() * sizeof(float), sh_mag, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mag);
            OrtValue* ins[2] = {in_mix, in_mag}; OrtValue* outs[2] = {nullptr, nullptr};
            bool ok = check_st(api, api->Run(sess, nullptr, in_n, ins, 2, out_n, 2, outs), "Demucs Run");
            api->ReleaseValue(in_mix); api->ReleaseValue(in_mag);
            if (!ok) return 3;
            float *sp_ptr = nullptr, *tm_ptr = nullptr;
            api->GetTensorMutableData(outs[0], reinterpret_cast<void**>(&sp_ptr));
            api->GetTensorMutableData(outs[1], reinterpret_cast<void**>(&tm_ptr));
            auto ts2 = std::chrono::steady_clock::now();
            stft_proc.demucs_istft_slice(sp_ptr, s0, s1, spw.data());
            for (int s = 0; s < 6; ++s)
                for (int c = 0; c < 2; ++c) {
                    const float* sp = spw.data() + (static_cast<size_t>(s) * 2 + c) * slice_len;
                    const float* tm = tm_ptr + (static_cast<size_t>(s) * 2 + c) * L + s0;
                    float* dst = out_wav.data() + (static_cast<size_t>(s) * 2 + c) * slice_len;
                    for (int i = 0; i < slice_len; ++i) dst[i] = sp[i] + tm[i];
                }
            api->ReleaseValue(outs[0]); api->ReleaseValue(outs[1]);
            auto t1 = std::chrono::steady_clock::now();
            run_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            stft_ms = std::chrono::duration<double, std::milli>((ts1 - t0) + (t1 - ts2)).count();
        }
    } else {
        constexpr int L = stft::ROF_WIN_LEN, slice_len = 44100;
        constexpr int s0 = L - 11025 - slice_len, s1 = L - 11025;
        std::vector<float> stft_in(static_cast<size_t>(stft::ROF_N_BINS) * 2 * stft::ROF_T_FRAMES * 2);
        out_wav.resize(static_cast<size_t>(slice_len) * 2);
        int64_t shape[4] = {1, stft::ROF_N_BINS * 2, stft::ROF_T_FRAMES, 2};
        const char* in_n[] = {"stft_in"}; const char* out_n[] = {"stft_out"};
        for (int it = 0; it < 2; ++it) {
            auto t0 = std::chrono::steady_clock::now();
            stft_proc.roformer_stft(audio.data(), stft_in.data());
            auto ts1 = std::chrono::steady_clock::now();
            OrtValue *in_t = nullptr, *out_t = nullptr;
            api->CreateTensorWithDataAsOrtValue(mem, stft_in.data(), stft_in.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
            bool ok = check_st(api, api->Run(sess, nullptr, in_n, &in_t, 1, out_n, 1, &out_t), "Roformer Run");
            api->ReleaseValue(in_t);
            if (!ok) return 3;
            float* ptr = nullptr;
            api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&ptr));
            auto ts2 = std::chrono::steady_clock::now();
            stft_proc.roformer_istft_slice(ptr, s0, s1, out_wav.data());
            api->ReleaseValue(out_t);
            auto t1 = std::chrono::steady_clock::now();
            run_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            stft_ms = std::chrono::duration<double, std::milli>((ts1 - t0) + (t1 - ts2)).count();
        }
    }

    double snr = 999.0;
    if (!ref_file.empty()) {
        if (ep == "cpu") {
            save_bin(ref_file, out_wav);
        } else {
            std::vector<float> ref;
            if (load_bin(ref_file, ref, out_wav.size())) snr = calc_snr_db(ref, out_wav);
        }
    }

    std::printf("  %-8s | %-14s | load=%5.2fs | run=%7.1fms (stft=%4.1fms) | RTF=%.3f | rms=%.4f | SNR=%6.1fdB | RSS=%.0fMB\n",
                model.c_str(), ep.c_str(), load_s, run_ms, stft_ms, run_ms / hop_ms,
                calc_rms(out_wav), snr, peak_rss_mb());

    api->ReleaseSession(sess);
    api->ReleaseMemoryInfo(mem);
    api->ReleaseEnv(env);
    return 0;
}
