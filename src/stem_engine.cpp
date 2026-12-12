#define MINIAUDIO_IMPLEMENTATION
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
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include "../third_party/ort/onnxruntime_c_api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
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

int64_t now_steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool write_wav_16bit_stereo(const std::wstring& path, const float* interleaved, size_t frames, int sample_rate) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;

    const uint16_t num_ch = 2;
    const uint16_t bits = 16;
    const uint32_t sr = static_cast<uint32_t>(sample_rate);
    const uint32_t byte_rate = sr * num_ch * (bits / 8);
    const uint16_t block_align = num_ch * (bits / 8);
    const uint64_t data_bytes_64 = static_cast<uint64_t>(frames) * block_align;
    const uint32_t data_bytes = static_cast<uint32_t>(std::min<uint64_t>(data_bytes_64, 0x7FFFFFF0ULL));
    const uint32_t riff_size = 36u + data_bytes;
    const uint16_t pcm_fmt = 1;
    const uint32_t fmt_size = 16;

    std::fwrite("RIFF", 1, 4, f);
    std::fwrite(&riff_size, 4, 1, f);
    std::fwrite("WAVE", 1, 4, f);
    std::fwrite("fmt ", 1, 4, f);
    std::fwrite(&fmt_size, 4, 1, f);
    std::fwrite(&pcm_fmt, 2, 1, f);
    std::fwrite(&num_ch, 2, 1, f);
    std::fwrite(&sr, 4, 1, f);
    std::fwrite(&byte_rate, 4, 1, f);
    std::fwrite(&block_align, 2, 1, f);
    std::fwrite(&bits, 2, 1, f);
    std::fwrite("data", 1, 4, f);
    std::fwrite(&data_bytes, 4, 1, f);

    const size_t chunk_frames = 16384;
    std::vector<int16_t> buf(chunk_frames * 2);
    size_t pos = 0;
    const size_t max_frames = data_bytes / block_align;
    while (pos < max_frames) {
        size_t n = std::min(chunk_frames, max_frames - pos);
        const float* src = interleaved + pos * 2;
        for (size_t i = 0; i < n * 2; ++i) {
            float v = std::clamp(src[i], -1.0f, 1.0f);
            int iv = static_cast<int>(std::lround(v * 32767.0f));
            buf[i] = static_cast<int16_t>(std::clamp(iv, -32768, 32767));
        }
        std::fwrite(buf.data(), sizeof(int16_t), n * 2, f);
        pos += n;
    }
    std::fclose(f);
    return true;
}

// Decode M4A / AAC / MP4 / WMA / disguised-MP3 via built-in Windows Media Foundation (zero external DLLs)
bool decode_audio_via_mf(const std::wstring& path,
                         std::atomic<bool>& cancel_flag,
                         std::vector<float>& out_44k_stereo,
                         bool& was_cancelled) {
    was_cancelled = false;
    out_44k_stereo.clear();

    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co_ok = SUCCEEDED(hr_co);
    HRESULT hr_mf = MFStartup(MF_VERSION);
    if (FAILED(hr_mf)) {
        if (co_ok) CoUninitialize();
        return false;
    }

    bool ok = false;
    IMFSourceReader* reader = nullptr;
    IMFMediaType* partial = nullptr;
    IMFMediaType* actual = nullptr;

    do {
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader))) break;
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) break;

        if (FAILED(MFCreateMediaType(&partial))) break;
        partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, partial))) break;

        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &actual))) break;
        UINT32 src_ch = 0, src_sr = 0;
        if (FAILED(actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &src_ch)) || src_ch == 0) break;
        if (FAILED(actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &src_sr)) || src_sr == 0) break;

        std::vector<float> raw_stereo;
        raw_stereo.reserve(static_cast<size_t>(src_sr) * 60 * 2);

        for (;;) {
            if (cancel_flag.load()) { was_cancelled = true; break; }
            DWORD flags = 0;
            IMFSample* sample = nullptr;
            HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                if (sample) sample->Release();
                break;
            }
            if (sample) {
                IMFMediaBuffer* buf = nullptr;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                    BYTE* data = nullptr;
                    DWORD cb = 0;
                    if (SUCCEEDED(buf->Lock(&data, nullptr, &cb)) && data && cb >= sizeof(float) * src_ch) {
                        const float* fptr = reinterpret_cast<const float*>(data);
                        const size_t n_fr = cb / (sizeof(float) * src_ch);
                        size_t old_sz = raw_stereo.size();
                        raw_stereo.resize(old_sz + n_fr * 2);
                        float* dst = raw_stereo.data() + old_sz;
                        if (src_ch == 1) {
                            for (size_t i = 0; i < n_fr; ++i) { dst[i * 2] = fptr[i]; dst[i * 2 + 1] = fptr[i]; }
                        } else if (src_ch == 2) {
                            std::memcpy(dst, fptr, n_fr * 2 * sizeof(float));
                        } else {
                            for (size_t i = 0; i < n_fr; ++i) {
                                dst[i * 2]     = fptr[i * src_ch];
                                dst[i * 2 + 1] = fptr[i * src_ch + 1];
                            }
                        }
                        buf->Unlock();
                    }
                    buf->Release();
                }
                sample->Release();
            }
        }

        if (was_cancelled || raw_stereo.size() < 2048) break;

        if (src_sr == static_cast<UINT32>(stft::SR)) {
            out_44k_stereo = std::move(raw_stereo);
            ok = true;
        } else {
            // High-quality stereo resampling to 44100 Hz via miniaudio resampler
            ma_resampler_config rcfg = ma_resampler_config_init(ma_format_f32, 2, src_sr, stft::SR, ma_resample_algorithm_linear);
            ma_resampler resampler{};
            if (ma_resampler_init(&rcfg, nullptr, &resampler) == MA_SUCCESS) {
                ma_uint64 in_frames = raw_stereo.size() / 2;
                ma_uint64 est_out = 0;
                ma_resampler_get_expected_output_frame_count(&resampler, in_frames, &est_out);
                out_44k_stereo.resize(static_cast<size_t>(est_out + 1024) * 2);
                ma_uint64 out_frames = est_out + 1024;
                if (ma_resampler_process_pcm_frames(&resampler, raw_stereo.data(), &in_frames,
                                                    out_44k_stereo.data(), &out_frames) == MA_SUCCESS) {
                    out_44k_stereo.resize(static_cast<size_t>(out_frames) * 2);
                    ok = !out_44k_stereo.empty();
                }
                ma_resampler_uninit(&resampler, nullptr);
            }
        }
    } while (false);

    if (actual) actual->Release();
    if (partial) partial->Release();
    if (reader) reader->Release();
    MFShutdown();
    if (co_ok) CoUninitialize();
    return ok;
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
        // Voc_FT single-pass: 100ms safe margin + 150ms jitter cushion (~0.65s total latency)
        win_len_    = stft::VOCFT_WIN_LEN;
        hop_blk_    = 6;   // 300ms
        fade_blk_   = 1;   // 50ms
        margin_blk_ = 2;   // 100ms
        jitter_blk_ = 3;   // 150ms -> ~0.65s latency (rock-solid vs GPU spikes)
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
    stats_.default_is_cable = false;
    input_level_.store(0.0f);
    int64_t now_ms = now_steady_ms();
    start_time_ms_.store(now_ms);
    last_sound_ms_.store(now_ms);
}

float StemEngine::soft_limit(float x) {
    constexpr float kKnee = 0.85f;
    constexpr float kCeiling = 0.995f;
    constexpr float kSpan = kCeiling - kKnee;
    float ax = std::fabs(x);
    if (ax <= kKnee) return x;
    float excess = (ax - kKnee) / kSpan;
    float y = kKnee + kSpan * std::tanh(excess);
    return (x >= 0.0f) ? y : -y;
}

double StemEngine::get_silent_seconds() const {
    if (!running_.load()) return 0.0;
    int64_t now_ms = now_steady_ms();
    int64_t ref_ms = std::max(last_sound_ms_.load(), start_time_ms_.load());
    return std::max(0.0, static_cast<double>(now_ms - ref_ms) / 1000.0);
}

std::vector<std::wstring> StemEngine::list_playback_devices() const {
    std::vector<std::wstring> out;
    ma_context ctx{};
    ma_backend backends[] = { ma_backend_wasapi, ma_backend_dsound, ma_backend_winmm };
    if (ma_context_init(backends, 3, nullptr, &ctx) != MA_SUCCESS) return out;
    ma_device_info* pPlay = nullptr;
    ma_uint32 nPlay = 0;
    if (ma_context_get_devices(&ctx, &pPlay, &nPlay, nullptr, nullptr) == MA_SUCCESS) {
        for (ma_uint32 i = 0; i < nPlay; ++i) {
            if (!is_virtual_cable_name(pPlay[i].name)) {
                out.push_back(utf8_to_wide(pPlay[i].name));
            }
        }
    }
    ma_context_uninit(&ctx);
    return out;
}

void StemEngine::set_preferred_output_device(const std::wstring& dev_name) {
    std::lock_guard<std::mutex> lk(mtx_);
    preferred_output_dev_ = dev_name;
}

std::wstring StemEngine::preferred_output_device() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return preferred_output_dev_;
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
    EngineStats s = stats_;
    s.input_level = input_level_.load();
    s.silent_sec = get_silent_seconds();
    return s;
}

void StemEngine::worker_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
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
            out_interleaved[i] = soft_limit(gv * v[i] + ga * a[i]);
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
        out_interleaved[i] = soft_limit(y);
    }
}

void StemEngine::push_input_frames(const float* frames, uint32_t frame_count) {
    // Lock-free input RMS metering & silence detection
    if (frame_count > 0) {
        double sum_sq = 0.0;
        const size_t n = static_cast<size_t>(frame_count) * 2;
        for (size_t i = 0; i < n; ++i) sum_sq += static_cast<double>(frames[i]) * frames[i];
        float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<double>(n)));
        // Visual perceptual meter curve: map -48dB..0dB -> 0..1
        float lvl = (rms > 1e-4f) ? std::clamp((20.0f * std::log10(rms) + 48.0f) / 48.0f, 0.0f, 1.0f) : 0.0f;
        float prev = input_level_.load();
        float smoothed = (lvl > prev) ? (0.65f * lvl + 0.35f * prev) : (0.18f * lvl + 0.82f * prev);
        input_level_.store(smoothed);
        if (rms > 2e-4f) last_sound_ms_.store(now_steady_ms());
    }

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
                if (jobq_.size() >= 3) {
                    jobq_.pop_front();
                    stats_.dropped++;
                }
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

    // Detect if user accidentally set Windows system default playback device to CABLE Input
    bool def_is_cable = false;
    for (ma_uint32 i = 0; i < nPlayback; ++i) {
        if (pPlayback[i].isDefault && is_virtual_cable_name(pPlayback[i].name)) {
            def_is_cable = true;
            break;
        }
    }

    std::wstring pref_dev = preferred_output_device();
    const ma_device_id* play_id = nullptr;
    std::string play_name;

    // 1. Honor user's preferred real playback device if connected
    if (!pref_dev.empty()) {
        for (ma_uint32 i = 0; i < nPlayback; ++i) {
            if (!is_virtual_cable_name(pPlayback[i].name) && utf8_to_wide(pPlayback[i].name) == pref_dev) {
                play_id = &pPlayback[i].id; play_name = pPlayback[i].name; break;
            }
        }
    }
    // 2. Otherwise system default non-cable playback device
    if (!play_id) {
        for (ma_uint32 i = 0; i < nPlayback; ++i) {
            if (pPlayback[i].isDefault && !is_virtual_cable_name(pPlayback[i].name)) {
                play_id = &pPlayback[i].id; play_name = pPlayback[i].name; break;
            }
        }
    }
    // 3. Fallback: first real non-secondary-virtual device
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
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stats_.output_device_name = utf8_to_wide(play_name);
        stats_.default_is_cable = def_is_cable;
    }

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
    input_level_.store(0.0f);
}

bool StemEngine::infer_full_window_offline(const float* win_interleaved,
                                           std::vector<float>& stems_out,
                                           std::string& err_out) {
    const int L = win_len_;
    if (backend_ == Backend::VocFt) {
        stft_.vocft_stft(win_interleaved, buf_mag_.data());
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

        std::vector<float> vox_full(static_cast<size_t>(L) * 2);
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
            stft_.vocft_istft_slice(buf_spec_acc_.data(), 0, L, vox_full.data());
        } else {
            stft_.vocft_istft_slice(out_ptr, 0, L, vox_full.data());
            ort_->api->ReleaseValue(out_t);
        }
        stems_out.resize(static_cast<size_t>(L) * 2);
        for (size_t i = 0; i < stems_out.size(); ++i) {
            stems_out[i] = vox_full[i] * stft::VOCFT_COMPENSATE;
        }
        return true;
    }

    if (backend_ == Backend::Roformer) {
        stft_.roformer_stft(win_interleaved, buf_mag_.data());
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
        stems_out.resize(static_cast<size_t>(L) * 2);
        stft_.roformer_istft_slice(out_ptr, 0, L, stems_out.data());
        ort_->api->ReleaseValue(out_t);
        return true;
    }

    // HTDemucs-6s: 6 stems planar -> interleaved per stem [6 * L * 2]
    float* l_ptr = buf_mix_planar_.data();
    float* r_ptr = buf_mix_planar_.data() + L;
    for (int i = 0; i < L; ++i) {
        l_ptr[i] = win_interleaved[i * 2];
        r_ptr[i] = win_interleaved[i * 2 + 1];
    }
    stft_.demucs_stft(win_interleaved, buf_mag_.data());
    int64_t sh_mix[3] = {1, 2, L};
    int64_t sh_mag[4] = {1, 4, stft::DEMUCS_FREQ_BINS, stft::DEMUCS_FRAMES};
    OrtValue *in_mix = nullptr, *in_mag = nullptr;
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

    float *spec_ptr = nullptr, *time_ptr = nullptr;
    ort_->api->GetTensorMutableData(outs[0], reinterpret_cast<void**>(&spec_ptr));
    ort_->api->GetTensorMutableData(outs[1], reinterpret_cast<void**>(&time_ptr));

    std::vector<float> spec_full(static_cast<size_t>(6) * 2 * L);
    stft_.demucs_istft_slice(spec_ptr, 0, L, spec_full.data());

    stems_out.resize(static_cast<size_t>(6) * L * 2);
    for (int s = 0; s < 6; ++s) {
        const float* sp_l = spec_full.data() + (static_cast<size_t>(s) * 2) * L;
        const float* sp_r = spec_full.data() + (static_cast<size_t>(s) * 2 + 1) * L;
        const float* tm_l = time_ptr + (static_cast<size_t>(s) * 2) * L;
        const float* tm_r = time_ptr + (static_cast<size_t>(s) * 2 + 1) * L;
        float* dst = stems_out.data() + static_cast<size_t>(s) * L * 2;
        for (int i = 0; i < L; ++i) {
            dst[i * 2]     = sp_l[i] + tm_l[i];
            dst[i * 2 + 1] = sp_r[i] + tm_r[i];
        }
    }
    ort_->api->ReleaseValue(outs[0]);
    ort_->api->ReleaseValue(outs[1]);
    return true;
}

bool StemEngine::separate_audio_file(const std::wstring& input_path,
                                     Mode mode,
                                     std::atomic<bool>& cancel_flag,
                                     ProgressCallback progress_cb,
                                     OfflineResult& out_res,
                                     std::string& err_out) {
    out_res = OfflineResult{};
    auto t0 = std::chrono::steady_clock::now();

    // Stop live streaming before reusing ONNX session
    stop();

    if (progress_cb) progress_cb(0.02f, L"解码音频中…");
    std::vector<float> mix;
    ma_decoder_config dec_cfg = ma_decoder_config_init(ma_format_f32, 2, stft::SR);
    ma_decoder dec{};
    if (ma_decoder_init_file_w(input_path.c_str(), &dec_cfg, &dec) == MA_SUCCESS) {
        std::vector<float> tmp(65536 * 2);
        for (;;) {
            ma_uint64 got = 0;
            ma_result mr = ma_decoder_read_pcm_frames(&dec, tmp.data(), 65536, &got);
            if (got > 0) {
                mix.insert(mix.end(), tmp.data(), tmp.data() + got * 2);
            }
            if (got == 0 || (mr != MA_SUCCESS && mr != MA_AT_END)) break;
            if (cancel_flag.load()) {
                ma_decoder_uninit(&dec);
                out_res.cancelled = true;
                return false;
            }
        }
        ma_decoder_uninit(&dec);
    } else {
        // Fallback to Windows Media Foundation (supports M4A / AAC / MP4 video / WMA / disguised MP3)
        bool mf_cancelled = false;
        if (!decode_audio_via_mf(input_path, cancel_flag, mix, mf_cancelled)) {
            if (mf_cancelled) { out_res.cancelled = true; return false; }
            err_out = "无法解码该媒体文件（支持 MP3 / WAV / FLAC / M4A / AAC / MP4 / WMA）";
            return false;
        }
    }

    const size_t n_frames = mix.size() / 2;
    if (n_frames < 4410) {
        err_out = "音频过短（不足 0.1 秒）或内容为空";
        return false;
    }
    out_res.duration_sec = static_cast<double>(n_frames) / stft::SR;

    if (progress_cb) progress_cb(0.05f, L"加载模型中…");
    if (!load_model(mode, err_out)) return false;

    const int L = win_len_;
    const int step = L / 2; // 50% overlap Hann-windowed OLA
    const int n_out_stems = (backend_ == Backend::Demucs6) ? 6 : 1; // 1 = vocals (inst = mix - vocals)

    // Reflect-pad both sides by step so start & end sit inside high-weight center of windows
    const size_t pad_total = n_frames + static_cast<size_t>(step) * 2 + static_cast<size_t>(L);
    std::vector<float> padded(pad_total * 2, 0.0f);
    for (int i = 0; i < step; ++i) {
        size_t src_idx = std::min<size_t>(n_frames - 1, static_cast<size_t>(step - i) % std::max<size_t>(1, n_frames));
        padded[static_cast<size_t>(i) * 2]     = mix[src_idx * 2];
        padded[static_cast<size_t>(i) * 2 + 1] = mix[src_idx * 2 + 1];
    }
    std::memcpy(padded.data() + static_cast<size_t>(step) * 2, mix.data(), n_frames * 2 * sizeof(float));
    for (size_t i = 0; i < static_cast<size_t>(step) + static_cast<size_t>(L); ++i) {
        size_t rev = (i < n_frames) ? (n_frames - 1 - i) : 0;
        size_t dst_i = static_cast<size_t>(step) + n_frames + i;
        padded[dst_i * 2]     = mix[rev * 2];
        padded[dst_i * 2 + 1] = mix[rev * 2 + 1];
    }

    // Raised cosine (Hann) blending window across L
    std::vector<double> blend(L);
    constexpr double kPi = 3.14159265358979323846;
    for (int i = 0; i < L; ++i) {
        blend[i] = 0.5 - 0.5 * std::cos(2.0 * kPi * (i + 1) / (L + 1));
    }

    std::vector<double> acc(static_cast<size_t>(n_out_stems) * pad_total * 2, 0.0);
    std::vector<double> wsum(pad_total, 0.0);
    std::vector<float> chunk_stems;

    std::vector<size_t> starts;
    for (size_t st = 0; st < n_frames + static_cast<size_t>(step); st += static_cast<size_t>(step)) {
        starts.push_back(st);
    }

    for (size_t idx = 0; idx < starts.size(); ++idx) {
        if (cancel_flag.load()) {
            out_res.cancelled = true;
            return false;
        }
        const size_t st = starts[idx];
        if (!infer_full_window_offline(padded.data() + st * 2, chunk_stems, err_out)) return false;

        for (int s = 0; s < n_out_stems; ++s) {
            const float* src = chunk_stems.data() + static_cast<size_t>(s) * L * 2;
            double* dst = acc.data() + (static_cast<size_t>(s) * pad_total + st) * 2;
            for (int i = 0; i < L; ++i) {
                double w = blend[i];
                dst[i * 2]     += static_cast<double>(src[i * 2]) * w;
                dst[i * 2 + 1] += static_cast<double>(src[i * 2 + 1]) * w;
            }
        }
        for (int i = 0; i < L; ++i) wsum[st + i] += blend[i];

        if (progress_cb) {
            float p = 0.06f + 0.88f * static_cast<float>(idx + 1) / static_cast<float>(starts.size());
            wchar_t msg[64];
            swprintf(msg, 64, L"精分 %d%%", static_cast<int>(std::round(p * 100.0f)));
            progress_cb(p, msg);
        }
    }

    if (progress_cb) progress_cb(0.96f, L"写出 WAV…");

    // Determine parent directory and base stem name
    size_t slash = input_path.find_last_of(L"\\/");
    std::wstring parent = (slash != std::wstring::npos) ? input_path.substr(0, slash) : L".";
    std::wstring fname  = (slash != std::wstring::npos) ? input_path.substr(slash + 1) : input_path;
    size_t dot = fname.find_last_of(L'.');
    std::wstring stem_name = (dot != std::wstring::npos) ? fname.substr(0, dot) : fname;

    if (backend_ != Backend::Demucs6) {
        out_res.out_dir = parent;
        std::vector<float> vox(n_frames * 2), inst(n_frames * 2);
        double v_sq = 0.0, a_sq = 0.0;
        for (size_t i = 0; i < n_frames; ++i) {
            double inv_w = 1.0 / std::max(wsum[step + i], 1e-8);
            float vl = soft_limit(static_cast<float>(acc[(step + i) * 2] * inv_w));
            float vr = soft_limit(static_cast<float>(acc[(step + i) * 2 + 1] * inv_w));
            float al = soft_limit(mix[i * 2] - vl);
            float ar = soft_limit(mix[i * 2 + 1] - vr);
            vox[i * 2] = vl; vox[i * 2 + 1] = vr;
            inst[i * 2] = al; inst[i * 2 + 1] = ar;
            v_sq += (double)vl * vl + (double)vr * vr;
            a_sq += (double)al * al + (double)ar * ar;
        }
        out_res.vocals_rms = std::sqrt(v_sq / static_cast<double>(n_frames * 2));
        out_res.inst_rms   = std::sqrt(a_sq / static_cast<double>(n_frames * 2));

        std::wstring f_vox  = parent + L"\\" + stem_name + L"_纯人声.wav";
        std::wstring f_inst = parent + L"\\" + stem_name + L"_纯伴奏.wav";
        if (!write_wav_16bit_stereo(f_vox, vox.data(), n_frames, stft::SR) ||
            !write_wav_16bit_stereo(f_inst, inst.data(), n_frames, stft::SR)) {
            err_out = "无法写入导出 WAV 文件，请检查目标目录写入权限";
            return false;
        }
        out_res.created_files = { f_vox, f_inst };
    } else {
        std::wstring sub = parent + L"\\" + stem_name + L"_6轨分轨";
        CreateDirectoryW(sub.c_str(), nullptr);
        out_res.out_dir = sub;

        struct StemOut { int idx; const wchar_t* name; };
        static const StemOut kOut[6] = {
            { STEM_VOCALS, L"01_人声_vocals.wav" },
            { STEM_PIANO,  L"02_钢琴_piano.wav"  },
            { STEM_GUITAR, L"03_吉他_guitar.wav" },
            { STEM_DRUMS,  L"04_鼓组_drums.wav"  },
            { STEM_BASS,   L"05_贝斯_bass.wav"   },
            { STEM_OTHER,  L"06_其他_other.wav"  },
        };
        std::vector<float> buf_s(n_frames * 2);
        for (auto& so : kOut) {
            const double* src = acc.data() + static_cast<size_t>(so.idx) * pad_total * 2;
            double sq = 0.0;
            for (size_t i = 0; i < n_frames; ++i) {
                double inv_w = 1.0 / std::max(wsum[step + i], 1e-8);
                float l = soft_limit(static_cast<float>(src[(step + i) * 2] * inv_w));
                float r = soft_limit(static_cast<float>(src[(step + i) * 2 + 1] * inv_w));
                buf_s[i * 2] = l;
                buf_s[i * 2 + 1] = r;
                sq += (double)l * l + (double)r * r;
            }
            if (so.idx == STEM_VOCALS) {
                out_res.vocals_rms = std::sqrt(sq / static_cast<double>(n_frames * 2));
            } else {
                out_res.inst_rms += std::sqrt(sq / static_cast<double>(n_frames * 2)) / 5.0;
            }
            std::wstring fp = sub + L"\\" + so.name;
            if (!write_wav_16bit_stereo(fp, buf_s.data(), n_frames, stft::SR)) {
                err_out = "无法写入 6 轨 WAV 文件，请检查目标目录权限";
                return false;
            }
            out_res.created_files.push_back(fp);
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    out_res.elapsed_sec = std::chrono::duration<double>(t1 - t0).count();
    if (progress_cb) progress_cb(1.0f, L"导出完成");
    return true;
}

} // namespace engine
