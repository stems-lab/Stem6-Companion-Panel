#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#include "../third_party/miniaudio.h"

#include "stem_engine.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "../third_party/ort/onnxruntime_c_api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace engine {

namespace {

using OrtGetApiBaseFn = const OrtApiBase* (ORT_API_CALL*)();
using OrtAppendDmlFn  = OrtStatus* (ORT_API_CALL*)(OrtSessionOptions*, int);

struct MinimalOrtDmlApi {
    OrtStatus* (ORT_API_CALL* SessionOptionsAppendExecutionProvider_DML)(OrtSessionOptions* options, int device_id);
};

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

bool is_virtual_cable_name(const std::string& name) {
    std::string low = to_lower_ascii(name);
    return low.find("cable input") != std::string::npos ||
           low.find("cable output") != std::string::npos ||
           low.find("vb-audio") != std::string::npos ||
           low.find("virtual cable") != std::string::npos;
}

bool is_cable_output_name(const std::string& name) {
    std::string low = to_lower_ascii(name);
    return low.find("cable output") != std::string::npos;
}

bool file_exists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

} // namespace

struct StemEngine::OrtState {
    HMODULE h_ort = nullptr;
    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtMemoryInfo* mem_info = nullptr;
    OrtSession* session = nullptr;

    ~OrtState() {
        release_session();
        if (api) {
            if (mem_info) { api->ReleaseMemoryInfo(mem_info); mem_info = nullptr; }
            if (env) { api->ReleaseEnv(env); env = nullptr; }
        }
    }

    void release_session() {
        if (api && session) {
            api->ReleaseSession(session);
            session = nullptr;
        }
    }

    bool check_status(OrtStatus* st, std::string& err) {
        if (!st) return true;
        err = api->GetErrorMessage(st);
        api->ReleaseStatus(st);
        return false;
    }

    bool ensure_initialized(const std::wstring& base_dir, std::string& err) {
        if (api && env && mem_info) return true;
        if (!h_ort) {
            std::wstring dll_path = base_dir + L"\\onnxruntime.dll";
            if (file_exists(dll_path)) {
                SetDllDirectoryW(base_dir.c_str());
                h_ort = LoadLibraryW(dll_path.c_str());
            }
            if (!h_ort) h_ort = LoadLibraryW(L"onnxruntime.dll");
            if (!h_ort) {
                err = "无法加载 onnxruntime.dll（请确认与程序同目录）";
                return false;
            }
        }
        auto get_base = reinterpret_cast<OrtGetApiBaseFn>(GetProcAddress(h_ort, "OrtGetApiBase"));
        if (!get_base) {
            err = "onnxruntime.dll 缺少 OrtGetApiBase 导出符号";
            return false;
        }
        const OrtApiBase* base = get_base();
        api = base->GetApi(ORT_API_VERSION);
        for (uint32_t v = ORT_API_VERSION; !api && v >= 17; --v) {
            api = base->GetApi(v);
        }
        if (!api) {
            err = "onnxruntime.dll API 版本不兼容";
            return false;
        }
        if (!check_status(api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "stem6_native", &env), err)) return false;
        if (!check_status(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem_info), err)) return false;
        return true;
    }

    bool try_append_dml(OrtSessionOptions* opts) {
        const void* dml_api_void = nullptr;
        OrtStatus* st = api->GetExecutionProviderApi("DML", ORT_API_VERSION, &dml_api_void);
        if (!st && dml_api_void) {
            auto* dml_api = reinterpret_cast<const MinimalOrtDmlApi*>(dml_api_void);
            if (dml_api->SessionOptionsAppendExecutionProvider_DML) {
                OrtStatus* st2 = dml_api->SessionOptionsAppendExecutionProvider_DML(opts, 0);
                if (!st2) return true;
                api->ReleaseStatus(st2);
            }
        } else if (st) {
            api->ReleaseStatus(st);
        }
        auto fn = reinterpret_cast<OrtAppendDmlFn>(
            GetProcAddress(h_ort, "OrtSessionOptionsAppendExecutionProvider_DML"));
        if (fn) {
            OrtStatus* st2 = fn(opts, 0);
            if (!st2) return true;
            api->ReleaseStatus(st2);
        }
        return false;
    }
};

struct StemEngine::AudioState {
    ma_context ctx{};
    bool ctx_init = false;
    ma_device cap_dev{};
    bool cap_init = false;
    ma_device play_dev{};
    bool play_init = false;

    void stop_all() {
        if (cap_init)  { ma_device_uninit(&cap_dev); cap_init = false; }
        if (play_init) { ma_device_uninit(&play_dev); play_init = false; }
        if (ctx_init)  { ma_context_uninit(&ctx); ctx_init = false; }
    }
    ~AudioState() { stop_all(); }
};

StemEngine::StemEngine(const std::wstring& base_dir, LogCallback log_cb)
    : base_dir_(base_dir), log_cb_(std::move(log_cb)) {
    for (auto& g : g6_) g.store(1.0f);
    ort_ = new OrtState();
    audio_ = new AudioState();

    has_roformer_ = file_exists(base_dir_ + L"\\models\\roformer_vocals_wfp16.onnx");
    has_6stem_    = file_exists(base_dir_ + L"\\models\\htdemucs_6s_3.9s_wfp16.onnx");

    micro_in_.resize(MICRO_FADE);
    micro_out_.resize(MICRO_FADE);
    for (int i = 0; i < MICRO_FADE; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(MICRO_FADE - 1);
        micro_in_[i] = t;
        micro_out_[i] = 1.0f - t;
    }
    apply_mode_geometry(Mode::TwoStemFast);
}

StemEngine::~StemEngine() {
    stop();
    delete audio_;
    delete ort_;
}

std::vector<Mode> StemEngine::available_modes() const {
    std::vector<Mode> out = { Mode::TwoStemFast, Mode::TwoStemHQ };
    if (has_6stem_) out.push_back(Mode::SixStem);
    return out;
}

std::wstring StemEngine::mode_display_name(Mode mode) const {
    if (mode == Mode::TwoStemFast) return L"2轨极速";
    if (mode == Mode::TwoStemHQ)   return has_roformer_ ? L"2轨顶级" : L"2轨高质";
    return L"6轨精细";
}

StemEngine::Backend StemEngine::backend_for(Mode mode) const {
    if (mode == Mode::SixStem) return Backend::Demucs6;
    if (mode == Mode::TwoStemHQ && has_roformer_) return Backend::Roformer;
    return Backend::VocFt;
}

void StemEngine::log(const std::string& kind, const std::string& msg) {
    if (log_cb_) log_cb_(kind, msg);
}

void StemEngine::apply_mode_geometry(Mode mode) {
    mode_ = mode;
    backend_ = backend_for(mode);
    use_denoise_ = (mode == Mode::TwoStemHQ && backend_ == Backend::VocFt);

    if (mode == Mode::TwoStemFast) {
        // Voc_FT single-pass: 100ms safe margin (> 87ms half-window) avoids edge artifacts!
        win_len_    = stft::VOCFT_WIN_LEN;
        hop_blk_    = 6;   // 300ms
        fade_blk_   = 1;   // 50ms
        margin_blk_ = 2;   // 100ms
        jitter_blk_ = 2;   // 100ms -> ~0.58s latency
    } else if (mode == Mode::TwoStemHQ && backend_ == Backend::VocFt) {
        // Voc_FT HQ: UVR dual-pass denoise + 250ms sweet-spot margin + 150ms crossfade
        win_len_    = stft::VOCFT_WIN_LEN;
        hop_blk_    = 12;  // 600ms
        fade_blk_   = 3;   // 150ms
        margin_blk_ = 5;   // 250ms
        jitter_blk_ = 3;   // 150ms -> ~1.18s latency
    } else if (mode == Mode::TwoStemHQ && backend_ == Backend::Roformer) {
        // MelBand Roformer 2.4s flagship vocals
        win_len_    = stft::ROF_WIN_LEN;
        hop_blk_    = 20;  // 1000ms
        fade_blk_   = 3;   // 150ms
        margin_blk_ = 5;   // 250ms
        jitter_blk_ = 4;   // 200ms -> ~1.95s latency
    } else {
        // HTDemucs-6s 3.9s
        win_len_    = stft::DEMUCS_WIN_LEN;
        hop_blk_    = 10;  // 500ms
        fade_blk_   = 1;   // 50ms
        margin_blk_ = 2;   // 100ms
        jitter_blk_ = 3;   // 150ms -> ~0.90s latency
    }

    hop_samp_    = hop_blk_ * BLOCK;
    fade_samp_   = fade_blk_ * BLOCK;
    margin_samp_ = margin_blk_ * BLOCK;
    slice_start_ = win_len_ - margin_samp_ - hop_samp_ - fade_samp_;
    slice_end_   = win_len_ - margin_samp_;

    fade_in_.resize(fade_samp_);
    fade_out_.resize(fade_samp_);
    for (int i = 0; i < fade_samp_; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(fade_samp_ - 1);
        fade_in_[i] = t;
        fade_out_[i] = 1.0f - t;
    }
}

void StemEngine::unload_model() {
    if (ort_) ort_->release_session();
    loaded_backend_ = -1;
}

bool StemEngine::load_model(Mode mode, std::string& err_out) {
    apply_mode_geometry(mode);
    int b_id = static_cast<int>(backend_);

    // Prepare worker buffers for the active mode geometry even when reusing the same ONNX session!
    const int seg_len = slice_end_ - slice_start_;
    if (backend_ == Backend::VocFt) {
        buf_mag_.assign(static_cast<size_t>(4) * stft::VOCFT_DIM_F * stft::VOCFT_DIM_T, 0.0f);
        buf_mag_neg_.assign(buf_mag_.size(), 0.0f);
        buf_spec_acc_.assign(buf_mag_.size(), 0.0f);
        buf_istft_.assign(static_cast<size_t>(seg_len) * 2, 0.0f);
    } else if (backend_ == Backend::Roformer) {
        buf_mag_.assign(static_cast<size_t>(stft::ROF_N_BINS) * 2 * stft::ROF_T_FRAMES * 2, 0.0f);
        buf_istft_.assign(static_cast<size_t>(seg_len) * 2, 0.0f);
    } else {
        buf_mix_planar_.assign(static_cast<size_t>(2) * stft::DEMUCS_WIN_LEN, 0.0f);
        buf_mag_.assign(static_cast<size_t>(4) * stft::DEMUCS_FREQ_BINS * stft::DEMUCS_FRAMES, 0.0f);
        buf_istft_.assign(static_cast<size_t>(6) * 2 * seg_len, 0.0f);
    }

    bool need_session = !(ort_->session && loaded_backend_ == b_id);
    if (need_session) {
        unload_model();
        if (!ort_->ensure_initialized(base_dir_, err_out)) return false;

        std::wstring model_file;
        bool disable_fusion = false;
        if (backend_ == Backend::VocFt) {
            model_file = base_dir_ + L"\\models\\mdx_voc_ft_fp16.onnx";
            disable_fusion = false;
        } else if (backend_ == Backend::Roformer) {
            model_file = base_dir_ + L"\\models\\roformer_vocals_wfp16.onnx";
            disable_fusion = true; // Critical for Roformer numerical accuracy on DirectML!
        } else {
            model_file = base_dir_ + L"\\models\\htdemucs_6s_3.9s_wfp16.onnx";
            disable_fusion = true; // Critical for HTDemucs-6s numerical accuracy on DirectML!
        }

        if (!file_exists(model_file)) {
            err_out = "找不到所需模型文件，请检查 models 文件夹是否完整";
            return false;
        }

        OrtSessionOptions* opts = nullptr;
        if (!ort_->check_status(ort_->api->CreateSessionOptions(&opts), err_out)) return false;

        ort_->api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
        ort_->api->EnableMemPattern(opts);
        ort_->api->EnableCpuMemArena(opts);
        ort_->api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
        if (disable_fusion) {
            OrtStatus* st = ort_->api->AddSessionConfigEntry(opts, "ep.dml.disable_graph_fusion", "1");
            if (st) ort_->api->ReleaseStatus(st);
        }

        stats_.using_dml = ort_->try_append_dml(opts);
        OrtStatus* st = ort_->api->CreateSession(ort_->env, model_file.c_str(), opts, &ort_->session);
        ort_->api->ReleaseSessionOptions(opts);
        if (!ort_->check_status(st, err_out)) return false;
        loaded_backend_ = b_id;
    }

    // Warmup & measure real end-to-end window time for current mode
    std::vector<float> dummy_win(static_cast<size_t>(win_len_) * 2, 0.0f);
    int runs = need_session ? 2 : 1;
    for (int r = 0; r < runs; ++r) {
        auto tw0 = std::chrono::steady_clock::now();
        if (backend_ == Backend::VocFt) {
            stft_.vocft_stft(dummy_win.data(), buf_mag_.data());
            int64_t shape[4] = {1, 4, stft::VOCFT_DIM_F, stft::VOCFT_DIM_T};
            const char* in_names[] = {"input"};
            const char* out_names[] = {"output"};
            OrtValue* in_t = nullptr;
            ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_.data(),
                buf_mag_.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
            OrtValue* out_t = nullptr;
            bool ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, &in_t, 1, out_names, 1, &out_t), err_out);
            ort_->api->ReleaseValue(in_t);
            if (!ok) return false;
            float* out_ptr = nullptr;
            ort_->api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&out_ptr));
            if (use_denoise_) {
                std::memcpy(buf_spec_acc_.data(), out_ptr, buf_spec_acc_.size() * sizeof(float));
                ort_->api->ReleaseValue(out_t);
                for (size_t i = 0; i < buf_mag_.size(); ++i) buf_mag_neg_[i] = -buf_mag_[i];
                OrtValue* in_n = nullptr;
                ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_neg_.data(),
                    buf_mag_neg_.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_n);
                OrtValue* out_n = nullptr;
                ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, &in_n, 1, out_names, 1, &out_n), err_out);
                ort_->api->ReleaseValue(in_n);
                if (!ok) return false;
                float* neg_ptr = nullptr;
                ort_->api->GetTensorMutableData(out_n, reinterpret_cast<void**>(&neg_ptr));
                for (size_t i = 0; i < buf_spec_acc_.size(); ++i) buf_spec_acc_[i] = 0.5f * (buf_spec_acc_[i] - neg_ptr[i]);
                ort_->api->ReleaseValue(out_n);
                stft_.vocft_istft_slice(buf_spec_acc_.data(), slice_start_, slice_end_, buf_istft_.data());
            } else {
                stft_.vocft_istft_slice(out_ptr, slice_start_, slice_end_, buf_istft_.data());
                ort_->api->ReleaseValue(out_t);
            }
        } else if (backend_ == Backend::Roformer) {
            stft_.roformer_stft(dummy_win.data(), buf_mag_.data());
            int64_t shape[4] = {1, stft::ROF_N_BINS * 2, stft::ROF_T_FRAMES, 2};
            const char* in_names[] = {"stft_in"};
            const char* out_names[] = {"stft_out"};
            OrtValue* in_t = nullptr;
            ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_.data(),
                buf_mag_.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
            OrtValue* out_t = nullptr;
            bool ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, &in_t, 1, out_names, 1, &out_t), err_out);
            ort_->api->ReleaseValue(in_t);
            if (!ok) return false;
            float* out_ptr = nullptr;
            ort_->api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&out_ptr));
            stft_.roformer_istft_slice(out_ptr, slice_start_, slice_end_, buf_istft_.data());
            ort_->api->ReleaseValue(out_t);
        } else {
            stft_.demucs_stft(dummy_win.data(), buf_mag_.data());
            int64_t sh_mix[3] = {1, 2, stft::DEMUCS_WIN_LEN};
            int64_t sh_mag[4] = {1, 4, stft::DEMUCS_FREQ_BINS, stft::DEMUCS_FRAMES};
            OrtValue* in_mix = nullptr;
            OrtValue* in_mag = nullptr;
            ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mix_planar_.data(),
                buf_mix_planar_.size() * sizeof(float), sh_mix, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mix);
            ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_.data(),
                buf_mag_.size() * sizeof(float), sh_mag, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mag);
            const char* in_names[] = {"mix", "mag"};
            const char* out_names[] = {"out_spec", "out_time"};
            OrtValue* ins[2] = {in_mix, in_mag};
            OrtValue* outs[2] = {nullptr, nullptr};
            bool ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, ins, 2, out_names, 2, outs), err_out);
            ort_->api->ReleaseValue(in_mix);
            ort_->api->ReleaseValue(in_mag);
            if (!ok) return false;
            float* spec_ptr = nullptr;
            ort_->api->GetTensorMutableData(outs[0], reinterpret_cast<void**>(&spec_ptr));
            stft_.demucs_istft_slice(spec_ptr, slice_start_, slice_end_, buf_istft_.data());
            ort_->api->ReleaseValue(outs[0]);
            ort_->api->ReleaseValue(outs[1]);
        }
        auto tw1 = std::chrono::steady_clock::now();
        if (r == runs - 1) {
            double ms = std::chrono::duration<double, std::milli>(tw1 - tw0).count();
            stats_.infer_ms = ms;
            stats_.rtf = (ms / 1000.0) / (static_cast<double>(hop_samp_) / stft::SR);
            stats_.latency_sec = static_cast<double>(hop_samp_ + margin_samp_ + jitter_blk_ * BLOCK) / stft::SR + ms / 1000.0;
        }
    }
    return true;
}

void StemEngine::reset_stream_state() {
    std::lock_guard<std::mutex> lk(mtx_);
    pending_.clear();
    jobq_.clear();
    processed_.clear();
    in_acc_.clear();
    in_acc_.reserve(BLOCK * 4);
    ring_.assign(static_cast<size_t>(win_len_) * 2, 0.0f);
    out_cur_.assign(static_cast<size_t>(BLOCK) * 2, 0.0f);
    out_cur_pos_ = 0;
    out_cur_valid_ = false;
    playing_ = false;
    preroll_wait_ = 0;
    need_fade_in_ = true;
    last_sample_[0] = last_sample_[1] = 0.0f;
    has_prev_tail_ = false;
    stats_.windows = 0;
    stats_.underrun = 0;
    stats_.dropped = 0;
}

void StemEngine::set_2stem_gains(float gv, float ga) {
    gv_.store(gv);
    ga_.store(ga);
}

void StemEngine::set_6stem_gains(const std::array<float, 6>& gains) {
    for (int i = 0; i < 6; ++i) g6_[i].store(gains[i]);
    gv_.store(gains[STEM_VOCALS]);
    float sum = 0.0f;
    for (int i = 0; i < 6; ++i) if (i != STEM_VOCALS) sum += gains[i];
    ga_.store(sum / 5.0f);
}

EngineStats StemEngine::get_stats() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return stats_;
}

void StemEngine::worker_loop() {
    while (running_.load()) {
        std::vector<float> job;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait_for(lk, std::chrono::milliseconds(12), [this] {
                return !running_.load() || !jobq_.empty();
            });
            if (!running_.load()) break;
            if (!jobq_.empty()) {
                job = std::move(jobq_.front());
                jobq_.pop_front();
            }
        }
        if (!job.empty()) process_window(job);
    }
}

void StemEngine::process_window(const std::vector<float>& win_interleaved) {
    auto t0 = std::chrono::steady_clock::now();
    const int seg_len = slice_end_ - slice_start_;
    const int n_stems = (backend_ == Backend::Demucs6) ? 6 : 2;

    std::vector<float> orig_seg(static_cast<size_t>(seg_len) * 2);
    std::memcpy(orig_seg.data(),
                win_interleaved.data() + static_cast<size_t>(slice_start_) * 2,
                orig_seg.size() * sizeof(float));

    std::vector<float> stems_seg(static_cast<size_t>(n_stems) * seg_len * 2);
    std::string err;

    if (backend_ == Backend::VocFt) {
        stft_.vocft_stft(win_interleaved.data(), buf_mag_.data());
        int64_t shape[4] = {1, 4, stft::VOCFT_DIM_F, stft::VOCFT_DIM_T};
        const char* in_names[] = {"input"};
        const char* out_names[] = {"output"};
        OrtValue* in_t = nullptr;
        ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_.data(),
            buf_mag_.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
        OrtValue* out_t = nullptr;
        bool ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, &in_t, 1, out_names, 1, &out_t), err);
        ort_->api->ReleaseValue(in_t);
        if (!ok) { std::lock_guard<std::mutex> lk(mtx_); stats_.dropped++; return; }

        float* out_ptr = nullptr;
        ort_->api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&out_ptr));
        if (use_denoise_) {
            std::memcpy(buf_spec_acc_.data(), out_ptr, buf_spec_acc_.size() * sizeof(float));
            ort_->api->ReleaseValue(out_t);
            for (size_t i = 0; i < buf_mag_.size(); ++i) buf_mag_neg_[i] = -buf_mag_[i];
            OrtValue* in_n = nullptr;
            ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_neg_.data(),
                buf_mag_neg_.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_n);
            OrtValue* out_n = nullptr;
            ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, &in_n, 1, out_names, 1, &out_n), err);
            ort_->api->ReleaseValue(in_n);
            if (!ok) { std::lock_guard<std::mutex> lk(mtx_); stats_.dropped++; return; }
            float* neg_ptr = nullptr;
            ort_->api->GetTensorMutableData(out_n, reinterpret_cast<void**>(&neg_ptr));
            for (size_t i = 0; i < buf_spec_acc_.size(); ++i) buf_spec_acc_[i] = 0.5f * (buf_spec_acc_[i] - neg_ptr[i]);
            ort_->api->ReleaseValue(out_n);
            stft_.vocft_istft_slice(buf_spec_acc_.data(), slice_start_, slice_end_, buf_istft_.data());
        } else {
            stft_.vocft_istft_slice(out_ptr, slice_start_, slice_end_, buf_istft_.data());
            ort_->api->ReleaseValue(out_t);
        }

        // Voc_FT primary stem is VOCALS! stem 0 = vocals, stem 1 = orig - vocals
        float* vox_dst = stems_seg.data();
        float* inst_dst = stems_seg.data() + static_cast<size_t>(seg_len) * 2;
        const size_t total_f = static_cast<size_t>(seg_len) * 2;
        for (size_t i = 0; i < total_f; ++i) {
            float v = buf_istft_[i] * stft::VOCFT_COMPENSATE;
            vox_dst[i] = v;
            inst_dst[i] = orig_seg[i] - v;
        }
    } else if (backend_ == Backend::Roformer) {
        stft_.roformer_stft(win_interleaved.data(), buf_mag_.data());
        int64_t shape[4] = {1, stft::ROF_N_BINS * 2, stft::ROF_T_FRAMES, 2};
        const char* in_names[] = {"stft_in"};
        const char* out_names[] = {"stft_out"};
        OrtValue* in_t = nullptr;
        ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_.data(),
            buf_mag_.size() * sizeof(float), shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_t);
        OrtValue* out_t = nullptr;
        bool ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, &in_t, 1, out_names, 1, &out_t), err);
        ort_->api->ReleaseValue(in_t);
        if (!ok) { std::lock_guard<std::mutex> lk(mtx_); stats_.dropped++; return; }

        float* out_ptr = nullptr;
        ort_->api->GetTensorMutableData(out_t, reinterpret_cast<void**>(&out_ptr));
        stft_.roformer_istft_slice(out_ptr, slice_start_, slice_end_, buf_istft_.data());
        ort_->api->ReleaseValue(out_t);

        float* vox_dst = stems_seg.data();
        float* inst_dst = stems_seg.data() + static_cast<size_t>(seg_len) * 2;
        const size_t total_f = static_cast<size_t>(seg_len) * 2;
        for (size_t i = 0; i < total_f; ++i) {
            float v = buf_istft_[i];
            vox_dst[i] = v;
            inst_dst[i] = orig_seg[i] - v;
        }
    } else {
        const int L = stft::DEMUCS_WIN_LEN;
        float* l_ptr = buf_mix_planar_.data();
        float* r_ptr = buf_mix_planar_.data() + L;
        for (int i = 0; i < L; ++i) {
            l_ptr[i] = win_interleaved[i * 2];
            r_ptr[i] = win_interleaved[i * 2 + 1];
        }
        stft_.demucs_stft(win_interleaved.data(), buf_mag_.data());

        int64_t sh_mix[3] = {1, 2, L};
        int64_t sh_mag[4] = {1, 4, stft::DEMUCS_FREQ_BINS, stft::DEMUCS_FRAMES};
        OrtValue* in_mix = nullptr;
        OrtValue* in_mag = nullptr;
        ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mix_planar_.data(),
            buf_mix_planar_.size() * sizeof(float), sh_mix, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mix);
        ort_->api->CreateTensorWithDataAsOrtValue(ort_->mem_info, buf_mag_.data(),
            buf_mag_.size() * sizeof(float), sh_mag, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_mag);

        const char* in_names[] = {"mix", "mag"};
        const char* out_names[] = {"out_spec", "out_time"};
        OrtValue* ins[2] = {in_mix, in_mag};
        OrtValue* outs[2] = {nullptr, nullptr};
        bool ok = ort_->check_status(ort_->api->Run(ort_->session, nullptr, in_names, ins, 2, out_names, 2, outs), err);
        ort_->api->ReleaseValue(in_mix);
        ort_->api->ReleaseValue(in_mag);
        if (!ok) { std::lock_guard<std::mutex> lk(mtx_); stats_.dropped++; return; }

        float* spec_ptr = nullptr;
        float* time_ptr = nullptr;
        ort_->api->GetTensorMutableData(outs[0], reinterpret_cast<void**>(&spec_ptr));
        ort_->api->GetTensorMutableData(outs[1], reinterpret_cast<void**>(&time_ptr));
        stft_.demucs_istft_slice(spec_ptr, slice_start_, slice_end_, buf_istft_.data());

        for (int s = 0; s < 6; ++s) {
            const float* sp_l = buf_istft_.data() + (static_cast<size_t>(s) * 2) * seg_len;
            const float* sp_r = buf_istft_.data() + (static_cast<size_t>(s) * 2 + 1) * seg_len;
            const float* tm_l = time_ptr + (static_cast<size_t>(s) * 2) * L + slice_start_;
            const float* tm_r = time_ptr + (static_cast<size_t>(s) * 2 + 1) * L + slice_start_;
            float* dst = stems_seg.data() + static_cast<size_t>(s) * seg_len * 2;
            for (int i = 0; i < seg_len; ++i) {
                dst[i * 2]     = sp_l[i] + tm_l[i];
                dst[i * 2 + 1] = sp_r[i] + tm_r[i];
            }
        }
        ort_->api->ReleaseValue(outs[0]);
        ort_->api->ReleaseValue(outs[1]);
    }

    // Crossfade [0 .. fade_samp_) with previous tail
    if (has_prev_tail_) {
        for (int s = 0; s < n_stems; ++s) {
            float* dst = stems_seg.data() + static_cast<size_t>(s) * seg_len * 2;
            const float* prev = prev_stems_tail_.data() + static_cast<size_t>(s) * fade_samp_ * 2;
            for (int i = 0; i < fade_samp_; ++i) {
                float fi = fade_in_[i], fo = fade_out_[i];
                dst[i * 2]     = dst[i * 2]     * fi + prev[i * 2]     * fo;
                dst[i * 2 + 1] = dst[i * 2 + 1] * fi + prev[i * 2 + 1] * fo;
            }
        }
        for (int i = 0; i < fade_samp_; ++i) {
            float fi = fade_in_[i], fo = fade_out_[i];
            orig_seg[i * 2]     = orig_seg[i * 2]     * fi + prev_orig_tail_[i * 2]     * fo;
            orig_seg[i * 2 + 1] = orig_seg[i * 2 + 1] * fi + prev_orig_tail_[i * 2 + 1] * fo;
        }
    } else {
        for (int s = 0; s < n_stems; ++s) {
            float* dst = stems_seg.data() + static_cast<size_t>(s) * seg_len * 2;
            for (int i = 0; i < fade_samp_; ++i) {
                float fi = fade_in_[i];
                dst[i * 2] *= fi;
                dst[i * 2 + 1] *= fi;
            }
        }
        for (int i = 0; i < fade_samp_; ++i) {
            float fi = fade_in_[i];
            orig_seg[i * 2] *= fi;
            orig_seg[i * 2 + 1] *= fi;
        }
    }

    prev_stems_tail_.resize(static_cast<size_t>(n_stems) * fade_samp_ * 2);
    for (int s = 0; s < n_stems; ++s) {
        const float* src = stems_seg.data() + (static_cast<size_t>(s) * seg_len + hop_samp_) * 2;
        float* dst = prev_stems_tail_.data() + static_cast<size_t>(s) * fade_samp_ * 2;
        std::memcpy(dst, src, static_cast<size_t>(fade_samp_) * 2 * sizeof(float));
    }
    prev_orig_tail_.resize(static_cast<size_t>(fade_samp_) * 2);
    std::memcpy(prev_orig_tail_.data(),
                orig_seg.data() + static_cast<size_t>(hop_samp_) * 2,
                static_cast<size_t>(fade_samp_) * 2 * sizeof(float));
    has_prev_tail_ = true;

    std::vector<ProcessedBlock> out_blocks(hop_blk_);
    for (int b = 0; b < hop_blk_; ++b) {
        ProcessedBlock& pb = out_blocks[b];
        pb.num_stems = n_stems;
        pb.stems.resize(static_cast<size_t>(n_stems) * BLOCK * 2);
        pb.orig.resize(static_cast<size_t>(BLOCK) * 2);
        const int off = b * BLOCK;
        for (int s = 0; s < n_stems; ++s) {
            const float* src = stems_seg.data() + (static_cast<size_t>(s) * seg_len + off) * 2;
            float* dst = pb.stems.data() + static_cast<size_t>(s) * BLOCK * 2;
            std::memcpy(dst, src, static_cast<size_t>(BLOCK) * 2 * sizeof(float));
        }
        std::memcpy(pb.orig.data(), orig_seg.data() + static_cast<size_t>(off) * 2,
                    static_cast<size_t>(BLOCK) * 2 * sizeof(float));
    }

    auto t1 = std::chrono::steady_clock::now();
    double dt_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    std::lock_guard<std::mutex> lk(mtx_);
    stats_.windows++;
    stats_.infer_ms = (stats_.infer_ms <= 0.1) ? dt_ms : (0.7 * stats_.infer_ms + 0.3 * dt_ms);
    stats_.rtf = (stats_.infer_ms / 1000.0) / (static_cast<double>(hop_samp_) / stft::SR);
    stats_.latency_sec = static_cast<double>(hop_samp_ + margin_samp_ + jitter_blk_ * BLOCK) / stft::SR + stats_.infer_ms / 1000.0;
    for (auto& pb : out_blocks) processed_.push_back(std::move(pb));
    const size_t max_q = static_cast<size_t>(hop_blk_ + jitter_blk_ + 8);
    while (processed_.size() > max_q) processed_.pop_front();
}

void StemEngine::mix_block(const ProcessedBlock& blk, float* out_interleaved) {
    const size_t n_floats = static_cast<size_t>(BLOCK) * 2;
    if (blk.num_stems == 2) {
        const float gv = gv_.load();
        const float ga = ga_.load();
        if (std::fabs(gv - 1.0f) < 1e-3f && std::fabs(ga - 1.0f) < 1e-3f) {
            std::memcpy(out_interleaved, blk.orig.data(), n_floats * sizeof(float));
            return;
        }
        const float* v = blk.stems.data();
        const float* a = blk.stems.data() + n_floats;
        for (size_t i = 0; i < n_floats; ++i) {
            out_interleaved[i] = std::clamp(gv * v[i] + ga * a[i], -1.0f, 1.0f);
        }
        return;
    }

    float g[6];
    bool all_one = true;
    float min_g = 10.0f;
    for (int s = 0; s < 6; ++s) {
        g[s] = g6_[s].load();
        if (std::fabs(g[s] - 1.0f) >= 1e-3f) all_one = false;
        if (g[s] < min_g) min_g = g[s];
    }
    if (all_one) {
        std::memcpy(out_interleaved, blk.orig.data(), n_floats * sizeof(float));
        return;
    }

    const float w_res = (min_g > 0.01f) ? std::min(min_g, 1.0f) : 0.0f;
    const float* s0 = blk.stems.data();
    const float* s1 = s0 + n_floats;
    const float* s2 = s1 + n_floats;
    const float* s3 = s2 + n_floats;
    const float* s4 = s3 + n_floats;
    const float* s5 = s4 + n_floats;
    const float* orig = blk.orig.data();

    for (size_t i = 0; i < n_floats; ++i) {
        float y = g[0]*s0[i] + g[1]*s1[i] + g[2]*s2[i] + g[3]*s3[i] + g[4]*s4[i] + g[5]*s5[i];
        if (w_res > 0.0f) {
            float sum = s0[i] + s1[i] + s2[i] + s3[i] + s4[i] + s5[i];
            y += w_res * (orig[i] - sum);
        }
        out_interleaved[i] = std::clamp(y, -1.0f, 1.0f);
    }
}

void StemEngine::push_input_frames(const float* frames, uint32_t frame_count) {
    const size_t block_floats = static_cast<size_t>(BLOCK) * 2;
    in_acc_.insert(in_acc_.end(), frames, frames + static_cast<size_t>(frame_count) * 2);

    while (in_acc_.size() >= block_floats) {
        std::vector<float> blk(in_acc_.begin(), in_acc_.begin() + block_floats);
        in_acc_.erase(in_acc_.begin(), in_acc_.begin() + block_floats);

        std::vector<std::vector<float>> hop_blocks;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            pending_.push_back(std::move(blk));
            if (static_cast<int>(pending_.size()) >= hop_blk_) {
                hop_blocks.reserve(hop_blk_);
                for (int i = 0; i < hop_blk_; ++i) {
                    hop_blocks.push_back(std::move(pending_.front()));
                    pending_.pop_front();
                }
            }
        }
        if (!hop_blocks.empty()) {
            const size_t hop_floats = static_cast<size_t>(hop_samp_) * 2;
            const size_t ring_floats = static_cast<size_t>(win_len_) * 2;
            std::memmove(ring_.data(), ring_.data() + hop_floats, (ring_floats - hop_floats) * sizeof(float));
            float* tail = ring_.data() + (ring_floats - hop_floats);
            for (int i = 0; i < hop_blk_; ++i) {
                std::memcpy(tail + static_cast<size_t>(i) * block_floats,
                            hop_blocks[i].data(), block_floats * sizeof(float));
            }
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (jobq_.size() >= 2) jobq_.pop_front();
                jobq_.push_back(ring_);
            }
            cv_.notify_one();
        }
    }
}

void StemEngine::pull_output_frames(float* out, uint32_t frame_count) {
    uint32_t written = 0;
    while (written < frame_count) {
        if (!out_cur_valid_ || out_cur_pos_ >= static_cast<size_t>(BLOCK)) {
            ProcessedBlock pb;
            bool got = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!playing_) {
                    if (static_cast<int>(processed_.size()) >= hop_blk_) {
                        if (preroll_wait_ < jitter_blk_) {
                            preroll_wait_++;
                        } else {
                            playing_ = true;
                            need_fade_in_ = true;
                            pb = std::move(processed_.front());
                            processed_.pop_front();
                            got = true;
                        }
                    }
                } else {
                    if (!processed_.empty()) {
                        pb = std::move(processed_.front());
                        processed_.pop_front();
                        got = true;
                    } else {
                        stats_.underrun++;
                    }
                }
            }

            if (got) {
                mix_block(pb, out_cur_.data());
                if (need_fade_in_) {
                    for (int i = 0; i < MICRO_FADE; ++i) {
                        out_cur_[i * 2]     *= micro_in_[i];
                        out_cur_[i * 2 + 1] *= micro_in_[i];
                    }
                    need_fade_in_ = false;
                }
                out_cur_pos_ = 0;
                out_cur_valid_ = true;
            } else {
                const uint32_t rem = frame_count - written;
                float* dst = out + static_cast<size_t>(written) * 2;
                std::memset(dst, 0, static_cast<size_t>(rem) * 2 * sizeof(float));
                if (playing_ && (std::fabs(last_sample_[0]) > 1e-5f || std::fabs(last_sample_[1]) > 1e-5f)) {
                    uint32_t nf = std::min<uint32_t>(rem, MICRO_FADE);
                    for (uint32_t i = 0; i < nf; ++i) {
                        float fo = micro_out_[i];
                        dst[i * 2]     = last_sample_[0] * fo;
                        dst[i * 2 + 1] = last_sample_[1] * fo;
                    }
                    last_sample_[0] = last_sample_[1] = 0.0f;
                    need_fade_in_ = true;
                }
                return;
            }
        }

        const uint32_t avail = static_cast<uint32_t>(BLOCK - out_cur_pos_);
        const uint32_t take = std::min(frame_count - written, avail);
        const float* src = out_cur_.data() + out_cur_pos_ * 2;
        float* dst = out + static_cast<size_t>(written) * 2;
        std::memcpy(dst, src, static_cast<size_t>(take) * 2 * sizeof(float));
        last_sample_[0] = src[(take - 1) * 2];
        last_sample_[1] = src[(take - 1) * 2 + 1];
        out_cur_pos_ += take;
        written += take;
    }
}

void StemEngine::simulate_step(const float* in_interleaved, float* out_interleaved) {
    push_input_frames(in_interleaved, BLOCK);
    pull_output_frames(out_interleaved, BLOCK);
}

bool StemEngine::start_worker_only(Mode mode, std::string& err_out) {
    stop_worker_only();
    if (!load_model(mode, err_out)) return false;
    reset_stream_state();
    running_.store(true);
    worker_ = std::thread(&StemEngine::worker_loop, this);
    return true;
}

void StemEngine::stop_worker_only() {
    running_.store(false);
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool StemEngine::start(Mode mode, std::string& err_out) {
    stop();
    if (!load_model(mode, err_out)) return false;
    reset_stream_state();

    ma_backend backends[] = { ma_backend_wasapi, ma_backend_dsound, ma_backend_winmm };
    if (ma_context_init(backends, 3, nullptr, &audio_->ctx) != MA_SUCCESS) {
        err_out = "初始化 Windows 音频系统失败";
        return false;
    }
    audio_->ctx_init = true;

    ma_device_info* pPlayback = nullptr;
    ma_uint32 nPlayback = 0;
    ma_device_info* pCapture = nullptr;
    ma_uint32 nCapture = 0;
    if (ma_context_get_devices(&audio_->ctx, &pPlayback, &nPlayback, &pCapture, &nCapture) != MA_SUCCESS) {
        audio_->stop_all();
        err_out = "无法枚举系统音频设备";
        return false;
    }

    const ma_device_id* cap_id = nullptr;
    for (ma_uint32 i = 0; i < nCapture; ++i) {
        if (is_cable_output_name(pCapture[i].name)) { cap_id = &pCapture[i].id; break; }
    }
    if (!cap_id) {
        audio_->stop_all();
        err_out = "未检测到虚拟声卡「CABLE Output」。\n请先安装 VB-CABLE 并运行「重启音频服务（免重启电脑）.bat」。";
        return false;
    }

    auto is_secondary_virtual = [](const std::string& name) {
        std::string low = to_lower_ascii(name);
        return low.find("nvidia broadcast") != std::string::npos ||
               low.find("steam streaming") != std::string::npos;
    };
    const ma_device_id* play_id = nullptr;
    std::string play_name;
    for (ma_uint32 i = 0; i < nPlayback; ++i) {
        if (pPlayback[i].isDefault && !is_virtual_cable_name(pPlayback[i].name)) {
            play_id = &pPlayback[i].id; play_name = pPlayback[i].name; break;
        }
    }
    if (!play_id) {
        for (ma_uint32 i = 0; i < nPlayback; ++i) {
            if (!is_virtual_cable_name(pPlayback[i].name) && !is_secondary_virtual(pPlayback[i].name)) {
                play_id = &pPlayback[i].id; play_name = pPlayback[i].name; break;
            }
        }
    }
    if (!play_id) {
        for (ma_uint32 i = 0; i < nPlayback; ++i) {
            if (!is_virtual_cable_name(pPlayback[i].name)) {
                play_id = &pPlayback[i].id; play_name = pPlayback[i].name; break;
            }
        }
    }
    if (!play_id) {
        audio_->stop_all();
        err_out = "未找到可用的真实耳机或扬声器，请确认耳机/音箱已连接。";
        return false;
    }
    stats_.output_device_name = utf8_to_wide(play_name);

    running_.store(true);
    worker_ = std::thread(&StemEngine::worker_loop, this);

    ma_device_config cap_cfg = ma_device_config_init(ma_device_type_capture);
    cap_cfg.capture.pDeviceID = cap_id;
    cap_cfg.capture.format = ma_format_f32;
    cap_cfg.capture.channels = 2;
    cap_cfg.sampleRate = stft::SR;
    cap_cfg.periodSizeInMilliseconds = 20;
    cap_cfg.periods = 3;
    cap_cfg.pUserData = this;
    cap_cfg.dataCallback = [](ma_device* dev, void*, const void* pIn, ma_uint32 fc) {
        auto* self = static_cast<StemEngine*>(dev->pUserData);
        if (self && pIn && fc > 0) self->push_input_frames(static_cast<const float*>(pIn), fc);
    };
    if (ma_device_init(&audio_->ctx, &cap_cfg, &audio_->cap_dev) != MA_SUCCESS) {
        stop();
        err_out = "打开 VB-CABLE 采集流失败（请确认 CABLE Output 未被其他程序独占）";
        return false;
    }
    audio_->cap_init = true;

    ma_device_config play_cfg = ma_device_config_init(ma_device_type_playback);
    play_cfg.playback.pDeviceID = play_id;
    play_cfg.playback.format = ma_format_f32;
    play_cfg.playback.channels = 2;
    play_cfg.sampleRate = stft::SR;
    play_cfg.periodSizeInMilliseconds = 20;
    play_cfg.periods = 3;
    play_cfg.pUserData = this;
    play_cfg.dataCallback = [](ma_device* dev, void* pOut, const void*, ma_uint32 fc) {
        auto* self = static_cast<StemEngine*>(dev->pUserData);
        if (self && pOut && fc > 0) self->pull_output_frames(static_cast<float*>(pOut), fc);
    };
    if (ma_device_init(&audio_->ctx, &play_cfg, &audio_->play_dev) != MA_SUCCESS) {
        stop();
        err_out = "打开耳机/扬声器播放流失败";
        return false;
    }
    audio_->play_init = true;

    if (ma_device_start(&audio_->cap_dev) != MA_SUCCESS ||
        ma_device_start(&audio_->play_dev) != MA_SUCCESS) {
        stop();
        err_out = "启动音频流失败";
        return false;
    }
    return true;
}

void StemEngine::stop() {
    if (audio_) audio_->stop_all();
    stop_worker_only();
}

} // namespace engine
