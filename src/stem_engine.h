#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "stft_native.h"

namespace engine {

enum class Mode {
    TwoStemFast = 0, // Voc_FT single-pass (~0.60s latency, 100ms safe margin)
    TwoStemHQ   = 1, // Roformer (if roformer_vocals_wfp16.onnx exists, ~1.8s) OR Voc_FT dual-pass denoise (~1.2s)
    SixStem     = 2, // HTDemucs-6s 6-stem mixer (~0.88s latency, only if htdemucs_6s_3.9s_wfp16.onnx exists)
};

// HTDemucs-6s output order: 0=drums, 1=bass, 2=other, 3=vocals, 4=guitar, 5=piano
constexpr int STEM_DRUMS  = 0;
constexpr int STEM_BASS   = 1;
constexpr int STEM_OTHER  = 2;
constexpr int STEM_VOCALS = 3;
constexpr int STEM_GUITAR = 4;
constexpr int STEM_PIANO  = 5;

constexpr int BLOCK      = 2205; // 50ms fine-grained block
constexpr int MICRO_FADE = 256;  // 5.8ms click-free fade

struct EngineStats {
    double infer_ms = 0.0;
    double rtf = 0.0;
    double latency_sec = 0.0;
    int windows = 0;
    int underrun = 0;
    int dropped = 0;
    bool using_dml = false;
    bool default_is_cable = false;
    float input_level = 0.0f;
    double silent_sec = 0.0;
    std::wstring output_device_name;
};

struct OfflineResult {
    std::wstring out_dir;
    std::vector<std::wstring> created_files;
    double duration_sec = 0.0;
    double elapsed_sec = 0.0;
    double vocals_rms = 0.0;
    double inst_rms = 0.0;
    bool cancelled = false;
};

struct ProcessedBlock {
    int num_stems = 2; // 2 or 6
    std::vector<float> stems;
    std::vector<float> orig;
};

class StemEngine {
public:
    using LogCallback = std::function<void(const std::string& kind, const std::string& msg)>;
    using ProgressCallback = std::function<void(float progress_0_to_1, const std::wstring& stage)>;

    explicit StemEngine(const std::wstring& base_dir, LogCallback log_cb = nullptr);
    ~StemEngine();

    // Auto-detected model capabilities based on models\ directory contents
    bool has_roformer() const { return has_roformer_; }
    bool has_6stem() const { return has_6stem_; }
    std::vector<Mode> available_modes() const;
    std::wstring mode_display_name(Mode mode) const;

    // Playback device management (empty preferred = auto default real headphone/speaker)
    std::vector<std::wstring> list_playback_devices() const;
    void set_preferred_output_device(const std::wstring& dev_name);
    std::wstring preferred_output_device() const;

    bool load_model(Mode mode, std::string& err_out);
    void unload_model();

    bool start(Mode mode, std::string& err_out);
    void stop();

    bool is_running() const { return running_.load(); }
    Mode current_mode() const { return mode_; }
    EngineStats get_stats() const;
    float get_input_level() const { return input_level_.load(); }
    double get_silent_seconds() const;

    void set_2stem_gains(float gv, float ga);
    void set_6stem_gains(const std::array<float, 6>& gains);

    // Offline high-quality 50%-Hann overlap-add file separation (MP3 / WAV / FLAC -> WAV)
    bool separate_audio_file(const std::wstring& input_path,
                             Mode mode,
                             std::atomic<bool>& cancel_flag,
                             ProgressCallback progress_cb,
                             OfflineResult& out_res,
                             std::string& err_out);

    // Offline / simulation test helpers
    void simulate_step(const float* in_interleaved, float* out_interleaved);
    bool start_worker_only(Mode mode, std::string& err_out);
    void stop_worker_only();

    // Soft-knee limiter helper (exposed for unit verification)
    static float soft_limit(float x);

private:
    enum class Backend { VocFt = 0, Roformer = 1, Demucs6 = 2 };

    struct OrtState;
    struct AudioState;

    Backend backend_for(Mode mode) const;
    void apply_mode_geometry(Mode mode);
    void reset_stream_state();
    void worker_loop();
    void process_window(const std::vector<float>& win_interleaved);
    void mix_block(const ProcessedBlock& blk, float* out_interleaved);
    void push_input_frames(const float* frames, uint32_t frame_count);
    void pull_output_frames(float* out, uint32_t frame_count);
    void log(const std::string& kind, const std::string& msg);

    // Run single full window through currently loaded ONNX session -> planar stems [n_stems][win_len*2] (interleaved per stem)
    bool infer_full_window_offline(const float* win_interleaved,
                                   std::vector<float>& stems_out,
                                   std::string& err_out);

    std::wstring base_dir_;
    LogCallback log_cb_;
    stft::StftProcessor stft_;

    bool has_roformer_ = false;
    bool has_6stem_ = false;

    OrtState* ort_ = nullptr;
    AudioState* audio_ = nullptr;

    Mode mode_ = Mode::TwoStemFast;
    Backend backend_ = Backend::VocFt;
    int loaded_backend_ = -1;
    bool use_denoise_ = false;

    int win_len_ = stft::VOCFT_WIN_LEN;
    int hop_blk_ = 6;
    int fade_blk_ = 1;
    int margin_blk_ = 2;
    int jitter_blk_ = 2;
    int hop_samp_ = 6 * BLOCK;
    int fade_samp_ = 1 * BLOCK;
    int margin_samp_ = 2 * BLOCK;
    int slice_start_ = 0;
    int slice_end_ = 0;

    std::atomic<bool> running_{false};
    std::atomic<float> gv_{1.0f};
    std::atomic<float> ga_{1.0f};
    std::array<std::atomic<float>, 6> g6_;

    // Live input metering & silence diagnostics (lock-free)
    std::atomic<float> input_level_{0.0f};
    std::atomic<int64_t> last_sound_ms_{0};
    std::atomic<int64_t> start_time_ms_{0};

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::wstring preferred_output_dev_;
    std::deque<std::vector<float>> pending_;
    std::deque<std::vector<float>> jobq_;
    std::deque<ProcessedBlock> processed_;

    std::vector<float> in_acc_;
    std::vector<float> ring_;

    std::vector<float> out_cur_;
    size_t out_cur_pos_ = 0;
    bool out_cur_valid_ = false;
    bool playing_ = false;
    int preroll_wait_ = 0;
    bool need_fade_in_ = true;
    float last_sample_[2] = {0.0f, 0.0f};

    bool has_prev_tail_ = false;
    std::vector<float> prev_stems_tail_;
    std::vector<float> prev_orig_tail_;
    std::vector<float> fade_in_;
    std::vector<float> fade_out_;
    std::vector<float> micro_in_;
    std::vector<float> micro_out_;

    // Preallocated inference buffers
    std::vector<float> buf_mix_planar_;
    std::vector<float> buf_mag_;
    std::vector<float> buf_mag_neg_;
    std::vector<float> buf_spec_acc_;
    std::vector<float> buf_istft_;

    std::thread worker_;
    EngineStats stats_;
};

} // namespace engine
