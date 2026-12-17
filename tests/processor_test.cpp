#include "processor.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <stdexcept>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/videoio.hpp>
#include <unistd.h>

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check_photo(
    const timelapse::Source& source,
    const timelapse::Options& options,
    const std::filesystem::path& path,
    int expected_frame,
    int expected_total) {
    int last_progress = 0;
    int total_progress = 0;
    timelapse::generate_photo(source, options, path, {}, [&](int current, int total) {
        last_progress = current;
        total_progress = total;
    });
    const auto image = cv::imread(path.string());
    require(!image.empty(), "Could not read generated photo.");
    const int value = image.at<cv::Vec3b>(0, 0)[0];
    require(std::abs(value - (10 + 12 * expected_frame)) <= 5, "Incorrect last sampled frame.");
    require(last_progress == expected_total && total_progress == expected_total,
            "Progress did not cover the selected range.");
}

}  // namespace

int main() {
    const auto prefix = std::filesystem::temp_directory_path() /
        ("timelapse-processor-test-" + std::to_string(getpid()));
    const auto input = prefix.string() + ".avi";
    const auto photo = prefix.string() + ".jpg";
    const auto output = prefix.string() + ".mp4";
    try {
        cv::VideoWriter writer(input, cv::VideoWriter::fourcc('M', 'J', 'P', 'G'), 4.0, {32, 32});
        require(writer.isOpened(), "Could not create test video.");
        for (int index = 0; index < 16; ++index) {
            writer.write(cv::Mat(32, 32, CV_8UC3, cv::Scalar::all(10 + 12 * index)));
        }
        writer.release();

        const auto source = timelapse::open_source({input});
        timelapse::Options options;
        options.h265 = false;
        check_photo(source, options, photo, 15, 16);

        options.skip_start_seconds = 1.0;
        options.skip_end_seconds = 1.0;
        options.speed = 3;
        check_photo(source, options, photo, 10, 8);
        const int count = timelapse::generate_video(source, options, output, {}, {});
        require(count == 3, "Video did not use the selected range and sampling.");
        cv::VideoCapture result(output);
        cv::Mat first;
        require(result.read(first) && !first.empty(), "Could not read generated video.");
        require(std::abs(first.at<cv::Vec3b>(0, 0)[0] - 58) <= 8,
                "Generated video starts at the wrong frame.");
        result.release();

        options.duration_seconds = 1;
        check_photo(source, options, photo, 7, 4);
        options.duration_seconds = 0;
        options.speed = 1;
        options.skip_start_seconds = 0.5;
        options.skip_end_seconds = 0.5;
        check_photo(source, options, photo, 13, 12);

        options.skip_start_seconds = 2.0;
        options.skip_end_seconds = 2.0;
        bool rejected = false;
        try {
            timelapse::generate_photo(source, options, photo, {}, {});
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "An empty range must be rejected.");

        std::filesystem::remove(input);
        std::filesystem::remove(photo);
        std::filesystem::remove(output);
        return 0;
    } catch (const std::exception& error) {
        std::filesystem::remove(input);
        std::filesystem::remove(photo);
        std::filesystem::remove(output);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
