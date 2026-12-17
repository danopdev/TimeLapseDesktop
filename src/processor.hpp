#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

namespace timelapse {

enum class Effect {
    None,
    Average,
    EndlessAverage,
    AverageWeightedForLast,
    EndlessAverageWeightedForLast,
    AverageWeightedForLight,
    EndlessAverageWeightedForLight,
    LightestPixels,
    EndlessLightestPixels,
    Add,
    EndlessAdd,
    Hdr,
    Transition,
    DarkestPixels,
    EndlessDarkestPixels
};

struct Source {
    std::vector<std::filesystem::path> paths;
    bool is_video = false;
    int width = 0;
    int height = 0;
    int fps = 30;
    double video_fps = 30.0;
    int frame_count = 0;
    std::string name;
};

struct Options {
    int speed = 1;
    Effect effect = Effect::None;
    int effect_size = 2;
    int fps = 30;
    int duration_seconds = 0;
    double skip_start_seconds = 0.0;
    double skip_end_seconds = 0.0;
    int orientation = 0;
    bool align = false;
    bool crop = true;
    bool encode_4k = false;
    bool h265 = true;
    int jpeg_quality = 95;
    cv::Mat align_mask;
};

using CancelCheck = std::function<bool()>;
using ProgressCallback = std::function<void(int, int)>;

Source open_source(const std::vector<std::filesystem::path>& paths);
cv::Mat first_frame(const Source& source);
std::vector<cv::Mat> apply_effect(
    Effect effect,
    const cv::Mat& frame,
    std::vector<cv::Mat>& window,
    cv::Mat& rolling_state,
    int sampled_index,
    int size);
int generate_video(
    const Source& source,
    const Options& options,
    const std::filesystem::path& output_path,
    const CancelCheck& is_cancelled,
    const ProgressCallback& report_progress);
void generate_photo(
    const Source& source,
    const Options& options,
    const std::filesystem::path& output_path,
    const CancelCheck& is_cancelled,
    const ProgressCallback& report_progress);
std::filesystem::path default_output_path(const Source& source, bool photo);
std::string effect_name(Effect effect);
Effect effect_from_index(int index);

}  // namespace timelapse
