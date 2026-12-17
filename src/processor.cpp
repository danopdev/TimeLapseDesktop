#include "processor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <utility>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video.hpp>
#include <opencv2/videoio.hpp>

namespace timelapse {
namespace {

constexpr std::array<const char*, 15> kEffectNames = {
    "None",
    "Average",
    "Endless average",
    "Average weighted for last",
    "Endless average weighted for last",
    "Average weighted for light",
    "Endless average weighted for light",
    "Lightest pixels",
    "Endless lightest pixels",
    "Add",
    "Endless add",
    "HDR",
    "Transition",
    "Darkest pixels",
    "Endless darkest pixels",
};

bool has_extension(const std::filesystem::path& path, const std::vector<std::string>& values) {
    std::string extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return std::find(values.begin(), values.end(), extension) != values.end();
}

bool is_image(const std::filesystem::path& path) {
    static const std::vector<std::string> extensions = {
        ".bmp", ".gif", ".jpeg", ".jpg", ".png", ".tif", ".tiff", ".webp",
    };
    return has_extension(path, extensions);
}

bool is_video(const std::filesystem::path& path) {
    static const std::vector<std::string> extensions = {
        ".3gp", ".avi", ".m4v", ".mkv", ".mov", ".mp4", ".mpeg", ".mpg", ".webm", ".wmv",
    };
    return has_extension(path, extensions);
}

cv::Mat read_image(const std::filesystem::path& path) {
    cv::Mat frame = cv::imread(path.string(), cv::IMREAD_COLOR);
    if (frame.empty()) {
        throw std::runtime_error("Could not read image: " + path.filename().string());
    }
    return frame;
}

std::pair<int, int> output_size(const Source& source, const Options& options) {
    const bool portrait = options.orientation == 2 ||
        (options.orientation == 0 && source.height > source.width);
    const int long_edge = options.encode_4k ? 3840 : 1920;
    const int short_edge = options.encode_4k ? 2160 : 1080;
    return portrait ? std::make_pair(short_edge, long_edge)
                    : std::make_pair(long_edge, short_edge);
}

cv::Mat fit_frame(const cv::Mat& frame, int width, int height, bool crop) {
    const double scale = crop
        ? std::max(static_cast<double>(width) / frame.cols, static_cast<double>(height) / frame.rows)
        : std::min(static_cast<double>(width) / frame.cols, static_cast<double>(height) / frame.rows);
    const int scaled_width = std::max(1, cvRound(frame.cols * scale));
    const int scaled_height = std::max(1, cvRound(frame.rows * scale));
    cv::Mat resized;
    cv::resize(
        frame,
        resized,
        cv::Size(scaled_width, scaled_height),
        0,
        0,
        scale > 1.0 ? cv::INTER_LANCZOS4 : cv::INTER_AREA);
    if (crop) {
        const int x = std::max(0, (scaled_width - width) / 2);
        const int y = std::max(0, (scaled_height - height) / 2);
        return resized(cv::Rect(x, y, width, height)).clone();
    }
    cv::Mat output(height, width, frame.type(), cv::Scalar::all(0));
    const int x = std::max(0, (width - scaled_width) / 2);
    const int y = std::max(0, (height - scaled_height) / 2);
    resized.copyTo(output(cv::Rect(x, y, scaled_width, scaled_height)));
    return output;
}

cv::Mat align_frame(
    const cv::Mat& frame,
    const cv::Mat& reference,
    const cv::Mat& mask) {
    cv::Mat reference_gray;
    cv::Mat frame_gray;
    cv::cvtColor(reference, reference_gray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(frame, frame_gray, cv::COLOR_BGR2GRAY);
    reference_gray.convertTo(reference_gray, CV_32F);
    frame_gray.convertTo(frame_gray, CV_32F);
    if (!mask.empty() && cv::countNonZero(mask) > 0) {
        cv::Mat scaled_mask;
        if (mask.size() == reference.size()) {
            scaled_mask = mask;
        } else {
            cv::resize(mask, scaled_mask, reference.size(), 0.0, 0.0, cv::INTER_NEAREST);
        }
        cv::Mat excluded;
        cv::compare(scaled_mask, 0, excluded, cv::CMP_EQ);
        reference_gray.setTo(0, excluded);
        frame_gray.setTo(0, excluded);
    }
    const cv::Point2d shift = cv::phaseCorrelate(reference_gray, frame_gray);
    cv::Mat transform = (cv::Mat_<double>(2, 3) <<
        1.0, 0.0, -std::clamp(shift.x, -reference.cols / 4.0, reference.cols / 4.0),
        0.0, 1.0, -std::clamp(shift.y, -reference.rows / 4.0, reference.rows / 4.0));
    cv::Mat aligned;
    cv::warpAffine(
        frame,
        aligned,
        transform,
        frame.size(),
        cv::INTER_LANCZOS4,
        cv::BORDER_CONSTANT,
        cv::Scalar::all(0));
    return aligned;
}

cv::Mat select_pixels(const std::vector<cv::Mat>& frames, bool lightest) {
    std::vector<cv::Mat> gray_frames;
    gray_frames.reserve(frames.size());
    for (const auto& frame : frames) {
        cv::Mat gray;
        cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
        gray_frames.push_back(std::move(gray));
    }
    cv::Mat result = frames.front().clone();
    for (int row = 0; row < result.rows; ++row) {
        auto* output = result.ptr<cv::Vec3b>(row);
        for (int col = 0; col < result.cols; ++col) {
            size_t best = 0;
            for (size_t index = 1; index < frames.size(); ++index) {
                const uchar candidate = gray_frames[index].at<uchar>(row, col);
                const uchar current = gray_frames[best].at<uchar>(row, col);
                if ((lightest && candidate > current) || (!lightest && candidate < current)) {
                    best = index;
                }
            }
            output[col] = frames[best].at<cv::Vec3b>(row, col);
        }
    }
    return result;
}

cv::Mat saturate_8bit(const cv::Mat& input) {
    cv::Mat result;
    input.convertTo(result, CV_8UC3);
    return result;
}

cv::Mat to_float(const cv::Mat& frame) {
    cv::Mat result;
    frame.convertTo(result, CV_32FC3);
    return result;
}

void process_source(
    const Source& source,
    const Options& options,
    const CancelCheck& is_cancelled,
    const ProgressCallback& report_progress,
    const std::function<void(const cv::Mat&)>& consume) {
    int start_frame = 0;
    int end_frame = source.frame_count;
    if (source.is_video) {
        const double fps = source.video_fps;
        const double start = options.skip_start_seconds;
        const double end = options.skip_end_seconds;
        if (!std::isfinite(fps) || fps <= 0.0 || !std::isfinite(start) ||
            !std::isfinite(end) || start < 0.0 || end < 0.0 ||
            start + end >= source.frame_count / fps) {
            throw std::runtime_error("Start and end skips must leave at least one video frame.");
        }
        start_frame = static_cast<int>(std::ceil(start * fps));
        end_frame -= static_cast<int>(std::ceil(end * fps));
        if (start_frame >= end_frame) {
            throw std::runtime_error("Start and end skips must leave at least one video frame.");
        }
    }
    cv::VideoCapture capture;
    if (source.is_video && !capture.open(source.paths.front().string())) {
        throw std::runtime_error("Could not open video: " + source.paths.front().filename().string());
    }
    if (start_frame > 0 && !capture.set(cv::CAP_PROP_POS_FRAMES, start_frame)) {
        throw std::runtime_error("Could not seek to the selected start of the video.");
    }
    int max_frames = end_frame - start_frame;
    if (options.duration_seconds > 0) {
        max_frames = static_cast<int>(std::min(
            static_cast<long long>(max_frames),
            static_cast<long long>(options.duration_seconds) * source.fps));
    }
    std::vector<cv::Mat> window;
    cv::Mat rolling_state;
    cv::Mat reference;
    int sampled_index = 0;
    for (int index = 0; index < max_frames; ++index) {
        if (is_cancelled && is_cancelled()) {
            throw std::runtime_error("Generation cancelled.");
        }
        cv::Mat frame;
        if (source.is_video) {
            if (!capture.read(frame) || frame.empty()) {
                break;
            }
        } else {
            frame = read_image(source.paths.at(static_cast<size_t>(start_frame + index)));
            if (frame.size() != cv::Size(source.width, source.height)) {
                cv::resize(frame, frame, cv::Size(source.width, source.height));
            }
        }
        if (reference.empty()) {
            reference = frame.clone();
        }
        if (options.align) {
            frame = align_frame(frame, reference, options.align_mask);
        }
        if (index % std::max(1, options.speed) == 0) {
            auto outputs = apply_effect(
                options.effect,
                frame,
                window,
                rolling_state,
                sampled_index,
                std::max(2, options.effect_size));
            ++sampled_index;
            for (const auto& output : outputs) {
                if (is_cancelled && is_cancelled()) {
                    throw std::runtime_error("Generation cancelled.");
                }
                consume(output);
            }
        }
        if (report_progress && (index % 5 == 0 || index + 1 == max_frames)) {
            report_progress(std::min(index + 1, max_frames), max_frames);
        }
    }
}

}  // namespace

Source open_source(const std::vector<std::filesystem::path>& input_paths) {
    if (input_paths.empty()) {
        throw std::runtime_error("Select a video or at least one image.");
    }
    Source source;
    if (input_paths.size() == 1 && std::filesystem::is_directory(input_paths.front())) {
        for (const auto& entry : std::filesystem::directory_iterator(input_paths.front())) {
            if (entry.is_regular_file() && is_image(entry.path()) &&
                entry.path().filename().string().front() != '.') {
                source.paths.push_back(entry.path());
            }
        }
        std::sort(source.paths.begin(), source.paths.end(), [](const auto& first, const auto& second) {
            return first.filename().string() < second.filename().string();
        });
    } else if (input_paths.size() == 1 && is_video(input_paths.front())) {
        source.paths = input_paths;
        source.is_video = true;
    } else {
        for (const auto& path : input_paths) {
            if (is_image(path)) {
                source.paths.push_back(path);
            }
        }
        std::sort(source.paths.begin(), source.paths.end(), [](const auto& first, const auto& second) {
            return first.filename().string() < second.filename().string();
        });
    }
    if (source.paths.empty()) {
        throw std::runtime_error("No supported images or videos were found.");
    }

    if (source.is_video) {
        cv::VideoCapture capture(source.paths.front().string());
        if (!capture.isOpened()) {
            throw std::runtime_error("Could not open video: " + source.paths.front().filename().string());
        }
        source.width = cvRound(capture.get(cv::CAP_PROP_FRAME_WIDTH));
        source.height = cvRound(capture.get(cv::CAP_PROP_FRAME_HEIGHT));
        source.video_fps = capture.get(cv::CAP_PROP_FPS);
        if (!std::isfinite(source.video_fps) || source.video_fps <= 0.0) {
            throw std::runtime_error("Could not read valid video frame rate.");
        }
        source.fps = std::max(1, cvRound(source.video_fps));
        source.frame_count = cvRound(capture.get(cv::CAP_PROP_FRAME_COUNT));
        capture.release();
        if (source.width <= 0 || source.height <= 0 || source.frame_count <= 0) {
            throw std::runtime_error("Could not read valid video metadata.");
        }
    } else {
        cv::Mat first = read_image(source.paths.front());
        source.width = first.cols;
        source.height = first.rows;
        source.fps = 30;
        source.frame_count = static_cast<int>(source.paths.size());
    }
    source.name = source.paths.front().stem().string();
    return source;
}

cv::Mat first_frame(const Source& source) {
    if (source.is_video) {
        cv::VideoCapture capture(source.paths.front().string());
        cv::Mat frame;
        if (!capture.isOpened() || !capture.read(frame) || frame.empty()) {
            throw std::runtime_error("Could not read the first video frame.");
        }
        return frame;
    }
    return read_image(source.paths.front());
}

std::vector<cv::Mat> apply_effect(
    Effect effect,
    const cv::Mat& frame,
    std::vector<cv::Mat>& window,
    cv::Mat& rolling_state,
    int sampled_index,
    int size) {
    if (effect == Effect::None) {
        return {frame};
    }
    if (effect == Effect::Transition) {
        if (window.empty()) {
            window.push_back(frame.clone());
            return {frame};
        }
        std::vector<cv::Mat> outputs;
        const cv::Mat previous = window.back();
        for (int step = 1; step <= size; ++step) {
            cv::Mat blended;
            cv::addWeighted(
                previous,
                static_cast<double>(size - step) / size,
                frame,
                static_cast<double>(step) / size,
                0.0,
                blended);
            outputs.push_back(std::move(blended));
        }
        window.back() = frame.clone();
        return outputs;
    }

    const bool endless = effect == Effect::EndlessAverage ||
        effect == Effect::EndlessAverageWeightedForLast ||
        effect == Effect::EndlessAverageWeightedForLight ||
        effect == Effect::EndlessLightestPixels ||
        effect == Effect::EndlessAdd ||
        effect == Effect::EndlessDarkestPixels;
    if (endless) {
        if (effect == Effect::EndlessLightestPixels || effect == Effect::EndlessDarkestPixels) {
            if (rolling_state.empty()) {
                rolling_state = frame.clone();
            } else {
                rolling_state = select_pixels(
                    {rolling_state, frame}, effect == Effect::EndlessLightestPixels);
            }
            return {rolling_state};
        }
        if (effect == Effect::EndlessAdd) {
            if (rolling_state.empty()) {
                rolling_state = to_float(frame);
            } else {
                cv::add(rolling_state, to_float(frame), rolling_state);
            }
            return {saturate_8bit(rolling_state)};
        }
        if (effect == Effect::EndlessAverageWeightedForLight) {
            cv::Mat powered;
            cv::pow(to_float(frame), 6.0, powered);
            if (rolling_state.empty()) {
                rolling_state = powered;
            } else {
                cv::add(rolling_state, powered, rolling_state);
            }
            cv::Mat average;
            rolling_state.convertTo(average, CV_32FC3, 1.0 / (sampled_index + 1));
            cv::pow(average, 1.0 / 6.0, average);
            return {saturate_8bit(average)};
        }
        if (rolling_state.empty()) {
            rolling_state = to_float(frame);
        } else {
            cv::add(rolling_state, to_float(frame), rolling_state);
        }
        const double count = sampled_index + 1;
        cv::Mat average;
        if (effect == Effect::EndlessAverageWeightedForLast && count > 1) {
            const int extra = static_cast<int>(count) / 2;
            cv::Mat weighted = rolling_state + to_float(frame) * extra;
            weighted.convertTo(average, CV_32FC3, 1.0 / (count + extra));
        } else {
            rolling_state.convertTo(average, CV_32FC3, 1.0 / count);
        }
        return {saturate_8bit(average)};
    }

    window.push_back(frame.clone());
    if (static_cast<int>(window.size()) > size) {
        window.erase(window.begin());
    }
    const bool waits_for_full_window =
        effect == Effect::LightestPixels ||
        effect == Effect::DarkestPixels ||
        effect == Effect::AverageWeightedForLight;
    if (waits_for_full_window && static_cast<int>(window.size()) < size) {
        return {};
    }
    if (effect == Effect::LightestPixels || effect == Effect::DarkestPixels) {
        return {select_pixels(window, effect == Effect::LightestPixels)};
    }

    cv::Mat sum = cv::Mat::zeros(frame.size(), CV_32FC3);
    for (const auto& item : window) {
        cv::add(sum, to_float(item), sum);
    }
    if (effect == Effect::Average) {
        cv::Mat average;
        sum.convertTo(average, CV_8UC3, 1.0 / window.size());
        return {average};
    }
    if (effect == Effect::AverageWeightedForLast) {
        const int extra = static_cast<int>(window.size()) / 2;
        cv::Mat weighted;
        cv::addWeighted(sum, 1.0, to_float(window.back()), extra, 0.0, weighted);
        cv::Mat average;
        weighted.convertTo(average, CV_8UC3, 1.0 / (window.size() + extra));
        return {average};
    }
    if (effect == Effect::Add) {
        return {saturate_8bit(sum)};
    }
    cv::Mat power;
    for (const auto& item : window) {
        cv::Mat powered;
        cv::pow(to_float(item), 6.0, powered);
        if (power.empty()) {
            power = powered;
        } else {
            cv::add(power, powered, power);
        }
    }
    power.convertTo(power, CV_32FC3, 1.0 / window.size());
    cv::pow(power, 1.0 / 6.0, power);
    return {saturate_8bit(power)};
}

int generate_video(
    const Source& source,
    const Options& options,
    const std::filesystem::path& output_path,
    const CancelCheck& is_cancelled,
    const ProgressCallback& report_progress) {
    const auto [width, height] = output_size(source, options);
    const int codec = options.h265
        ? cv::VideoWriter::fourcc('h', 'e', 'v', '1')
        : cv::VideoWriter::fourcc('m', 'p', '4', 'v');
    cv::VideoWriter writer;
    if (!writer.open(
            output_path.string(), codec, options.fps, cv::Size(width, height), true)) {
        throw std::runtime_error(
            "Could not create video. Try H.264 in Settings or install OpenCV with FFmpeg support.");
    }
    int output_count = 0;
    try {
        process_source(
            source, options, is_cancelled, report_progress,
            [&](const cv::Mat& frame) {
                writer.write(fit_frame(frame, width, height, options.crop));
                ++output_count;
            });
        writer.release();
    } catch (...) {
        writer.release();
        std::filesystem::remove(output_path);
        throw;
    }
    if (output_count == 0) {
        std::filesystem::remove(output_path);
        throw std::runtime_error("No frames were produced. Try a shorter effect window.");
    }
    return output_count;
}

void generate_photo(
    const Source& source,
    const Options& options,
    const std::filesystem::path& output_path,
    const CancelCheck& is_cancelled,
    const ProgressCallback& report_progress) {
    int width = source.width;
    int height = source.height;
    const bool portrait = options.orientation == 2 ||
        (options.orientation == 0 && source.height > source.width);
    if ((portrait && width > height) || (!portrait && width < height)) {
        std::swap(width, height);
    }
    cv::Mat last_frame;
    process_source(
        source, options, is_cancelled, report_progress,
        [&](const cv::Mat& frame) { last_frame = fit_frame(frame, width, height, options.crop); });
    if (last_frame.empty()) {
        throw std::runtime_error("No frames were produced. Try a shorter effect window.");
    }
    if (!cv::imwrite(
            output_path.string(),
            last_frame,
            {cv::IMWRITE_JPEG_QUALITY, std::clamp(options.jpeg_quality, 60, 100)})) {
        throw std::runtime_error("Could not save photo: " + output_path.filename().string());
    }
}

std::filesystem::path default_output_path(const Source& source, bool photo) {
    const char* home = std::getenv("HOME");
    if (home == nullptr) {
        throw std::runtime_error("The HOME directory is not available.");
    }
    const auto directory = std::filesystem::path(home) /
        (photo ? "Pictures" : "Videos") / "TimeLapse";
    std::filesystem::create_directories(directory);
    const std::string extension = photo ? ".jpg" : ".mp4";
    auto candidate = directory / (source.name + extension);
    for (int counter = 1; std::filesystem::exists(candidate) && counter < 999; ++counter) {
        const std::string number = counter < 10 ? "00" : counter < 100 ? "0" : "";
        candidate = directory / (source.name + "_" + number + std::to_string(counter) + extension);
    }
    if (std::filesystem::exists(candidate)) {
        throw std::runtime_error("Could not find an unused output filename.");
    }
    return candidate;
}

std::string effect_name(Effect effect) {
    return kEffectNames.at(static_cast<size_t>(effect));
}

Effect effect_from_index(int index) {
    if (index < 0 || index >= static_cast<int>(kEffectNames.size())) {
        return Effect::None;
    }
    return static_cast<Effect>(index);
}

}  // namespace timelapse
