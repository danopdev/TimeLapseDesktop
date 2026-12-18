#include "processor.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtkmm.h>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>
#include <unistd.h>

namespace {

const std::vector<int> kFpsValues = {5, 10, 15, 20, 25, 30, 60, 120, 240};

struct CommandLineOptions {
    std::filesystem::path input;
    std::optional<std::filesystem::path> output;
    timelapse::Effect effect = timelapse::Effect::None;
    int effect_size = 2;
    int speed = 1;
    double skip_start_seconds = 0.0;
    double skip_end_seconds = 0.0;
    bool force = false;
};

std::string command_line_usage(const char* executable) {
    std::ostringstream result;
    result << "Usage: " << executable << " --input FILE [options]\n"
           << "Generate a time-lapse video without opening the GUI.\n\n"
           << "Options:\n"
           << "  -i, --input FILE          Input video or image folder (required)\n"
           << "  -o, --output FILE         Output video path (default: current folder)\n"
           << "  --filter NAME             Filter (default: none)\n"
           << "  --filter-param N          Filter size, 2-20 (default: 2)\n"
           << "  --speed N                 Process every Nth source frame, 1-20 (default: 1)\n"
           << "  --trim-start SECONDS      Skip this many seconds at the start (default: 0)\n"
           << "  --trim-end SECONDS        Skip this many seconds at the end (default: 0)\n"
           << "  -f, --force               Overwrite an existing --output without asking\n"
           << "  -h, --help                Show this help\n\n"
           << "Filters: none, average, endless-average, average-weighted-for-last,\n"
           << "endless-average-weighted-for-last, average-weighted-for-light,\n"
           << "endless-average-weighted-for-light, lightest-pixels,\n"
           << "endless-lightest-pixels, add, endless-add, hdr, transition,\n"
           << "darkest-pixels, endless-darkest-pixels\n";
    return result.str();
}

std::string normalize_filter_name(const std::string& value) {
    std::string result;
    bool separator = true;
    for (const unsigned char character : value) {
        if (std::isalnum(character)) {
            result += static_cast<char>(std::tolower(character));
            separator = false;
        } else if (!separator) {
            result += '-';
            separator = true;
        }
    }
    if (!result.empty() && result.back() == '-') {
        result.pop_back();
    }
    return result;
}

timelapse::Effect parse_filter(const std::string& name) {
    const auto normalized = normalize_filter_name(name);
    for (int index = 0; index < 15; ++index) {
        const auto effect = timelapse::effect_from_index(index);
        if (normalize_filter_name(timelapse::effect_name(effect)) == normalized) {
            return effect;
        }
    }
    throw std::invalid_argument("Unknown filter '" + name + "'. Use --help to list filters.");
}

int parse_integer(const std::string& value, const std::string& option, int minimum, int maximum) {
    size_t parsed = 0;
    int result = 0;
    try {
        result = std::stoi(value, &parsed);
    } catch (const std::exception&) {
        throw std::invalid_argument(option + " must be an integer.");
    }
    if (parsed != value.size() || result < minimum || result > maximum) {
        throw std::invalid_argument(
            option + " must be between " + std::to_string(minimum) + " and " +
            std::to_string(maximum) + ".");
    }
    return result;
}

double parse_seconds(const std::string& value, const std::string& option) {
    size_t parsed = 0;
    double result = 0.0;
    try {
        result = std::stod(value, &parsed);
    } catch (const std::exception&) {
        throw std::invalid_argument(option + " must be a non-negative number of seconds.");
    }
    if (parsed != value.size() || !std::isfinite(result) || result < 0.0) {
        throw std::invalid_argument(option + " must be a non-negative number of seconds.");
    }
    return result;
}

CommandLineOptions parse_command_line(int argc, char* argv[]) {
    CommandLineOptions options;
    bool has_input = false;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--force" || argument == "-f") {
            options.force = true;
            continue;
        }
        const bool takes_value = argument == "--input" || argument == "-i" ||
            argument == "--output" || argument == "-o" || argument == "--filter" ||
            argument == "--filter-param" || argument == "--speed" ||
            argument == "--trim-start" || argument == "--trim-end";
        if (!takes_value) {
            throw std::invalid_argument("Unknown option '" + argument + "'. Use --help.");
        }
        if (index + 1 >= argc) {
            throw std::invalid_argument("Missing value for " + argument + ".");
        }
        const std::string value = argv[++index];
        if (argument == "--input" || argument == "-i") {
            options.input = value;
            has_input = true;
        } else if (argument == "--output" || argument == "-o") {
            options.output = value;
        } else if (argument == "--filter") {
            options.effect = parse_filter(value);
        } else if (argument == "--filter-param") {
            options.effect_size = parse_integer(value, argument, 2, 20);
        } else if (argument == "--speed") {
            options.speed = parse_integer(value, argument, 1, 20);
        } else if (argument == "--trim-start") {
            options.skip_start_seconds = parse_seconds(value, argument);
        } else if (argument == "--trim-end") {
            options.skip_end_seconds = parse_seconds(value, argument);
        }
    }
    if (!has_input || options.input.empty()) {
        throw std::invalid_argument("An input file or folder is required. Use --input FILE.");
    }
    return options;
}

std::string format_parameter(double value) {
    std::ostringstream result;
    result << std::setprecision(6) << std::defaultfloat << value;
    return result.str();
}

std::filesystem::path default_cli_output(
    const timelapse::Source& source,
    const CommandLineOptions& command) {
    std::string stem = source.name + "_filter-" +
        normalize_filter_name(timelapse::effect_name(command.effect)) +
        "_param-" + std::to_string(command.effect_size) +
        "_speed-" + std::to_string(command.speed) +
        "_trim-start-" + format_parameter(command.skip_start_seconds) +
        "s_trim-end-" + format_parameter(command.skip_end_seconds) + "s";
    for (uint64_t counter = 1;; ++counter) {
        const auto candidate = std::filesystem::current_path() /
            (stem + "_" + std::to_string(counter) + ".mp4");
        if (!std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
}

std::filesystem::path temporary_output_path(const std::filesystem::path& output) {
    const auto parent = output.parent_path();
    const std::string stem = "." + output.stem().string() +
        ".working-" + std::to_string(getpid());
    for (uint64_t counter = 0;; ++counter) {
        const auto candidate = parent /
            (stem + "-" + std::to_string(counter) + output.extension().string());
        if (!std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
}

bool confirm_overwrite(const std::filesystem::path& output, bool force) {
    if (!std::filesystem::exists(output)) {
        return true;
    }
    if (!std::filesystem::is_regular_file(output)) {
        throw std::runtime_error("Output exists and is not a regular file: " + output.string());
    }
    if (force) {
        return true;
    }
    if (!isatty(STDIN_FILENO)) {
        throw std::runtime_error(
            "Output already exists. Re-run with --force to overwrite it: " + output.string());
    }
    std::cout << "Output exists: " << output << "\nOverwrite? [y/N] " << std::flush;
    std::string response;
    std::getline(std::cin, response);
    std::transform(response.begin(), response.end(), response.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return response == "y" || response == "yes";
}

int run_command_line(int argc, char* argv[]) {
    for (int index = 1; index < argc; ++index) {
        if (std::string(argv[index]) == "--help" || std::string(argv[index]) == "-h") {
            std::cout << command_line_usage(argv[0]);
            return 0;
        }
    }
    try {
        const auto command = parse_command_line(argc, argv);
        const auto source = timelapse::open_source({command.input});
        timelapse::Options options;
        options.effect = command.effect;
        options.effect_size = command.effect_size;
        options.speed = command.speed;
        options.skip_start_seconds = command.skip_start_seconds;
        options.skip_end_seconds = command.skip_end_seconds;
        auto output = command.output ? *command.output : default_cli_output(source, command);
        if (output.extension().empty()) {
            output += ".mp4";
        }
        if (!confirm_overwrite(output, command.force)) {
            std::cerr << "Cancelled; output was not generated.\n";
            return 1;
        }

        const auto temporary = temporary_output_path(output);
        try {
            timelapse::generate_video(
                source,
                options,
                temporary,
                {},
                [](int current, int total) {
                    std::cerr << "\rProcessing " << current << " / " << total << " frames"
                              << std::flush;
                });
            std::cerr << '\n';
            std::filesystem::rename(temporary, output);
        } catch (...) {
            std::cerr << '\n';
            std::error_code cleanup_error;
            std::filesystem::remove(temporary, cleanup_error);
            if (cleanup_error) {
                std::cerr << "Could not remove temporary output " << temporary << ": "
                          << cleanup_error.message() << '\n';
            }
            throw;
        }
        std::cout << "Saved video: " << output << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 2;
    }
}

struct AppSettings {
    bool h265 = true;
    bool crop = true;
    bool encode_4k = false;
    bool dark_theme = true;
    int jpeg_quality = 95;
};

std::filesystem::path settings_path() {
    const char* home = std::getenv("HOME");
    if (home == nullptr) {
        return {};
    }
    return std::filesystem::path(home) / ".config" / "timelapse-desktop" / "settings.conf";
}

AppSettings load_settings() {
    AppSettings settings;
    const auto path = settings_path();
    if (path.empty()) {
        return settings;
    }
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        const std::string key = line.substr(0, separator);
        const std::string value = line.substr(separator + 1);
        if (key == "h265") {
            settings.h265 = value == "1";
        } else if (key == "crop") {
            settings.crop = value != "0";
        } else if (key == "encode_4k") {
            settings.encode_4k = value == "1";
        } else if (key == "dark_theme") {
            settings.dark_theme = value == "1";
        } else if (key == "jpeg_quality") {
            try {
                settings.jpeg_quality = std::clamp(std::stoi(value), 60, 100);
            } catch (const std::exception&) {
                settings.jpeg_quality = 95;
            }
        }
    }
    return settings;
}

void save_settings(const AppSettings& settings) {
    const auto path = settings_path();
    if (path.empty()) {
        throw std::runtime_error("The HOME directory is not available.");
    }
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path);
    if (!output) {
        throw std::runtime_error("Could not write settings to " + path.string());
    }
    output << "h265=" << settings.h265 << '\n'
           << "crop=" << settings.crop << '\n'
           << "encode_4k=" << settings.encode_4k << '\n'
           << "dark_theme=" << settings.dark_theme << '\n'
           << "jpeg_quality=" << settings.jpeg_quality << '\n';
}

std::string options_signature(
    const timelapse::Source& source,
    const timelapse::Options& options,
    unsigned int mask_revision) {
    std::ostringstream result;
    result << std::setprecision(17);
    for (const auto& path : source.paths) {
        result << path.string() << '\n';
    }
    result << options.speed << ':' << static_cast<int>(options.effect) << ':'
           << options.effect_size << ':' << options.fps << ':' << options.duration_seconds << ':'
           << options.skip_start_seconds << ':' << options.skip_end_seconds << ':'
           << options.orientation << ':' << options.align << ':' << options.crop << ':'
           << options.encode_4k << ':' << options.h265 << ':' << options.jpeg_quality << ':'
           << mask_revision;
    return result.str();
}

std::string format_time(double seconds) {
    const auto total = static_cast<long long>(std::max(0.0, seconds));
    std::ostringstream result;
    if (total >= 3600) {
        result << total / 3600 << ':' << std::setfill('0') << std::setw(2) << (total / 60) % 60;
    } else {
        result << total / 60;
    }
    result << ':' << std::setfill('0') << std::setw(2) << total % 60;
    return result.str();
}

Glib::RefPtr<Gdk::Pixbuf> pixbuf_from_mat(const cv::Mat& frame) {
    if (frame.empty()) {
        return {};
    }
    const double scale = std::min(
        1.0,
        std::min(800.0 / frame.cols, 620.0 / frame.rows));
    cv::Mat scaled;
    if (scale < 1.0) {
        cv::resize(
            frame,
            scaled,
            cv::Size(
                std::max(1, cvRound(frame.cols * scale)),
                std::max(1, cvRound(frame.rows * scale))),
            0,
            0,
            cv::INTER_AREA);
    } else {
        scaled = frame;
    }
    cv::Mat rgb;
    cv::cvtColor(scaled, rgb, cv::COLOR_BGR2RGB);
    const auto pixbuf = Gdk::Pixbuf::create_from_data(
        rgb.data,
        Gdk::COLORSPACE_RGB,
        false,
        8,
        scaled.cols,
        scaled.rows,
        static_cast<int>(rgb.step));
    return pixbuf->copy();
}

class MaskEditor final : public Gtk::Dialog {
public:
    MaskEditor(
        Gtk::Window& parent,
        const cv::Mat& frame,
        const cv::Mat& initial)
        : Gtk::Dialog("Edit alignment mask", parent, true),
          toolbar_(Gtk::ORIENTATION_VERTICAL, 6),
          zoom_controls_(Gtk::ORIENTATION_HORIZONTAL, 6),
          brush_controls_(Gtk::ORIENTATION_HORIZONTAL, 6),
          brush_scale_(Gtk::ORIENTATION_HORIZONTAL),
          scrolled_(),
          mask_(cv::Mat::zeros(frame.size(), CV_8UC1)),
          image_surface_(make_image_surface(frame)),
          overlay_surface_(Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, frame.cols, frame.rows)),
          image_width_(frame.cols),
          image_height_(frame.rows) {
        set_default_size(900, 680);
        add_button("Cancel", Gtk::RESPONSE_CANCEL);
        add_button("Apply", Gtk::RESPONSE_OK);
        auto* content = get_content_area();
        content->set_spacing(8);
        content->set_margin_start(10);
        content->set_margin_end(10);
        content->set_margin_top(10);
        content->set_margin_bottom(10);

        zoom_out_.set_tooltip_text("Zoom out");
        zoom_in_.set_tooltip_text("Zoom in");
        zoom_out_.signal_clicked().connect([this] { set_zoom(zoom_ * 0.8); });
        zoom_in_.signal_clicked().connect([this] { set_zoom(zoom_ * 1.25); });
        zoom_100_.signal_clicked().connect([this] { set_zoom(1.0); });
        zoom_200_.signal_clicked().connect([this] { set_zoom(2.0); });
        fit_.signal_clicked().connect(sigc::mem_fun(*this, &MaskEditor::fit_to_viewport));
        clear_.signal_clicked().connect(sigc::mem_fun(*this, &MaskEditor::clear_mask));
        all_.signal_clicked().connect(sigc::mem_fun(*this, &MaskEditor::select_all));
        for (auto* button : {
                 &zoom_out_, &zoom_in_, &zoom_100_, &zoom_200_, &fit_, &clear_, &all_}) {
            zoom_controls_.pack_start(*button, Gtk::PACK_SHRINK);
        }
        zoom_controls_.pack_start(zoom_label_, Gtk::PACK_EXPAND_WIDGET);
        zoom_label_.set_xalign(1.0F);
        toolbar_.pack_start(zoom_controls_, Gtk::PACK_SHRINK);
        brush_scale_.set_range(2, 200);
        brush_scale_.set_increments(1, 10);
        brush_scale_.set_digits(0);
        brush_scale_.set_value(brush_size_);
        brush_scale_.set_value_pos(Gtk::POS_RIGHT);
        brush_scale_.set_hexpand(true);
        brush_scale_.signal_value_changed().connect([this] {
            queue_cursor_draw();
            brush_size_ = brush_scale_.get_value();
            queue_cursor_draw();
        });
        brush_controls_.pack_start(brush_label_, Gtk::PACK_SHRINK);
        brush_controls_.pack_start(brush_scale_, Gtk::PACK_EXPAND_WIDGET);
        toolbar_.pack_start(brush_controls_, Gtk::PACK_SHRINK);
        brush_help_.set_text(
            "Red areas are used for alignment. Left-drag adds; right-drag erases. "
            "Clear all removes the custom mask (full frame is used).");
        brush_help_.set_xalign(0.0F);
        brush_help_.get_style_context()->add_class("dim-label");
        toolbar_.pack_start(brush_help_, Gtk::PACK_SHRINK);
        content->pack_start(toolbar_, Gtk::PACK_SHRINK);

        if (!initial.empty() && initial.size() == frame.size()) {
            initial.copyTo(mask_);
        }
        update_overlay(cv::Rect(0, 0, image_width_, image_height_));

        area_.set_size_request(1, 1);
        area_.set_halign(Gtk::ALIGN_START);
        area_.set_valign(Gtk::ALIGN_START);
        area_.set_hexpand(false);
        area_.set_vexpand(false);
        area_.add_events(
            Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK |
            Gdk::POINTER_MOTION_MASK | Gdk::LEAVE_NOTIFY_MASK);
        area_.signal_draw().connect(sigc::mem_fun(*this, &MaskEditor::on_canvas_draw));
        area_.signal_button_press_event().connect(
            sigc::mem_fun(*this, &MaskEditor::on_button_press));
        area_.signal_button_release_event().connect(
            sigc::mem_fun(*this, &MaskEditor::on_button_release));
        area_.signal_motion_notify_event().connect(
            sigc::mem_fun(*this, &MaskEditor::on_motion));
        area_.signal_leave_notify_event().connect(
            sigc::mem_fun(*this, &MaskEditor::on_leave));
        scrolled_.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
        scrolled_.set_size_request(640, 440);
        scrolled_.add(area_);
        scrolled_.signal_size_allocate().connect(
            sigc::mem_fun(*this, &MaskEditor::on_viewport_size_allocate));
        signal_show().connect([this] { fit_to_viewport(); });
        content->pack_start(scrolled_, Gtk::PACK_EXPAND_WIDGET);
        show_all_children();
    }

    cv::Mat mask() const {
        return cv::countNonZero(mask_) == 0 ? cv::Mat() : mask_.clone();
    }

private:
    static Cairo::RefPtr<Cairo::ImageSurface> make_image_surface(const cv::Mat& frame) {
        cv::Mat rgb;
        cv::cvtColor(frame, rgb, cv::COLOR_BGR2RGB);
        const auto pixbuf = Gdk::Pixbuf::create_from_data(
            rgb.data, Gdk::COLORSPACE_RGB, false, 8, rgb.cols, rgb.rows,
            static_cast<int>(rgb.step));
        auto surface = Cairo::ImageSurface::create(Cairo::FORMAT_RGB24, rgb.cols, rgb.rows);
        auto context = Cairo::Context::create(surface);
        Gdk::Cairo::set_source_pixbuf(context, pixbuf, 0, 0);
        context->paint();
        return surface;
    }

    void update_canvas_size() {
        const int width = std::max(1, cvRound(image_width_ * zoom_));
        const int height = std::max(1, cvRound(image_height_ * zoom_));
        if (canvas_width_ != width || canvas_height_ != height) {
            area_.set_size_request(width, height);
            canvas_width_ = width;
            canvas_height_ = height;
        }
        zoom_label_.set_text(std::to_string(cvRound(zoom_ * 100.0)) + "%");
        area_.queue_draw();
    }

    void set_zoom(double value) {
        fit_mode_ = false;
        zoom_ = std::clamp(value, 0.1, 8.0);
        update_canvas_size();
    }

    void fit_to_viewport() {
        fit_mode_ = true;
        const int width = std::max(1, scrolled_.get_allocated_width() - 24);
        const int height = std::max(1, scrolled_.get_allocated_height() - 24);
        zoom_ = std::min(
            static_cast<double>(width) / image_width_,
            static_cast<double>(height) / image_height_);
        zoom_ = std::clamp(zoom_, 0.01, 8.0);
        update_canvas_size();
    }

    void on_viewport_size_allocate(Gtk::Allocation&) {
        if (fit_mode_) {
            fit_to_viewport();
        }
    }

    bool on_canvas_draw(const Cairo::RefPtr<Cairo::Context>& context) {
        area_.get_style_context()->render_background(
            context,
            0,
            0,
            area_.get_allocated_width(),
            area_.get_allocated_height());
        context->save();
        context->scale(zoom_, zoom_);
        context->set_source(image_surface_, 0, 0);
        context->paint();
        context->set_source(overlay_surface_, 0, 0);
        context->paint();
        if (cursor_visible_) {
            context->arc(
                cursor_position_.x,
                cursor_position_.y,
                brush_size_ / (2.0 * zoom_),
                0,
                2.0 * G_PI);
            context->set_source_rgba(0.05, 0.05, 0.05, 0.9);
            context->set_line_width(3.0 / zoom_);
            context->stroke();
            context->arc(
                cursor_position_.x,
                cursor_position_.y,
                brush_size_ / (2.0 * zoom_),
                0,
                2.0 * G_PI);
            context->set_source_rgba(1.0, 1.0, 1.0, 0.95);
            context->set_line_width(1.0 / zoom_);
            context->stroke();
        }
        context->restore();
        return true;
    }

    bool on_button_press(GdkEventButton* event) {
        if (event->button == 1 || event->button == 3) {
            adding_ = event->button == 1;
            dragging_ = true;
            last_point_ = to_image_point(event->x, event->y);
            queue_cursor_draw();
            cursor_position_ = last_point_;
            cursor_visible_ = true;
            queue_cursor_draw();
            paint_point(last_point_, last_point_);
        }
        return true;
    }

    bool on_button_release(GdkEventButton* event) {
        if (dragging_ && (event->button == 1 || event->button == 3)) {
            dragging_ = false;
        }
        return true;
    }

    bool on_motion(GdkEventMotion* event) {
        queue_cursor_draw();
        cursor_position_ = to_image_point(event->x, event->y);
        cursor_visible_ = event->x >= 0 && event->y >= 0 &&
            event->x < image_width_ * zoom_ && event->y < image_height_ * zoom_;
        if (dragging_) {
            const cv::Point2d current = cursor_position_;
            paint_point(last_point_, current);
            last_point_ = current;
        }
        queue_cursor_draw();
        return true;
    }

    bool on_leave(GdkEventCrossing*) {
        queue_cursor_draw();
        cursor_visible_ = false;
        return true;
    }

    void queue_cursor_draw() {
        if (!cursor_visible_) {
            return;
        }
        const double radius = brush_size_ / 2.0 + 3.0;
        const int x = static_cast<int>(std::floor(cursor_position_.x * zoom_ - radius));
        const int y = static_cast<int>(std::floor(cursor_position_.y * zoom_ - radius));
        const int size = static_cast<int>(std::ceil(2.0 * radius)) + 2;
        area_.queue_draw_area(x, y, size, size);
    }

    cv::Point2d to_image_point(double x, double y) const {
        return {
            std::clamp(x / zoom_, 0.0, static_cast<double>(image_width_ - 1)),
            std::clamp(y / zoom_, 0.0, static_cast<double>(image_height_ - 1)),
        };
    }

    void paint_point(const cv::Point2d& from, const cv::Point2d& to) {
        const int radius = std::max(1, cvRound(brush_size_ / (2.0 * zoom_)));
        const int value = adding_ ? 255 : 0;
        const cv::Point start(cvRound(from.x), cvRound(from.y));
        const cv::Point end(cvRound(to.x), cvRound(to.y));
        if (start == end) {
            cv::circle(mask_, start, radius, cv::Scalar(value), cv::FILLED, cv::LINE_8);
        } else {
            cv::line(mask_, start, end, cv::Scalar(value), radius * 2, cv::LINE_8);
        }
        const int left = std::max(0, std::min(start.x, end.x) - radius - 1);
        const int top = std::max(0, std::min(start.y, end.y) - radius - 1);
        const int right = std::min(image_width_ - 1, std::max(start.x, end.x) + radius + 1);
        const int bottom = std::min(image_height_ - 1, std::max(start.y, end.y) + radius + 1);
        update_overlay(cv::Rect(left, top, right - left + 1, bottom - top + 1));
        const int x = static_cast<int>(std::floor(left * zoom_)) - 2;
        const int y = static_cast<int>(std::floor(top * zoom_)) - 2;
        const int x2 = static_cast<int>(std::ceil((right + 1) * zoom_)) + 2;
        const int y2 = static_cast<int>(std::ceil((bottom + 1) * zoom_)) + 2;
        area_.queue_draw_area(x, y, x2 - x, y2 - y);
    }

    void update_overlay(const cv::Rect& area) {
        overlay_surface_->flush();
        auto* pixels = overlay_surface_->get_data();
        const int stride = overlay_surface_->get_stride();
        // Cairo ARGB32 uses native-endian, premultiplied color channels.
        constexpr std::uint32_t selected = 0x6969171b;
        for (int y = area.y; y < area.y + area.height; ++y) {
            const auto* mask_row = mask_.ptr<uchar>(y);
            auto* overlay_row = reinterpret_cast<std::uint32_t*>(
                pixels + static_cast<size_t>(y) * stride);
            for (int x = area.x; x < area.x + area.width; ++x) {
                overlay_row[x] = mask_row[x] == 0 ? 0 : selected;
            }
        }
        overlay_surface_->mark_dirty(area.x, area.y, area.width, area.height);
    }

    void clear_mask() {
        mask_.setTo(0);
        update_overlay(cv::Rect(0, 0, image_width_, image_height_));
        area_.queue_draw();
    }

    void select_all() {
        mask_.setTo(255);
        update_overlay(cv::Rect(0, 0, image_width_, image_height_));
        area_.queue_draw();
    }

    Gtk::Box toolbar_;
    Gtk::Box zoom_controls_;
    Gtk::Box brush_controls_;
    Gtk::Label brush_label_{"Brush size (px)"};
    Gtk::Scale brush_scale_;
    Gtk::Button zoom_out_{"Zoom out"};
    Gtk::Button zoom_in_{"Zoom in"};
    Gtk::Button zoom_100_{"100%"};
    Gtk::Button zoom_200_{"200%"};
    Gtk::Button fit_{"Fit"};
    Gtk::Button clear_{"Clear all"};
    Gtk::Button all_{"Set all"};
    Gtk::Label zoom_label_;
    Gtk::Label brush_help_;
    Gtk::ScrolledWindow scrolled_;
    Gtk::DrawingArea area_;
    cv::Mat mask_;
    Cairo::RefPtr<Cairo::ImageSurface> image_surface_;
    Cairo::RefPtr<Cairo::ImageSurface> overlay_surface_;
    int image_width_;
    int image_height_;
    int canvas_width_ = 0;
    int canvas_height_ = 0;
    double zoom_ = 1.0;
    double brush_size_ = 18.0;
    bool fit_mode_ = true;
    bool dragging_ = false;
    bool adding_ = true;
    bool cursor_visible_ = false;
    cv::Point2d last_point_;
    cv::Point2d cursor_position_;
};

class TimeLapseWindow final : public Gtk::ApplicationWindow {
public:
    TimeLapseWindow()
        : header_(),
          root_(Gtk::ORIENTATION_VERTICAL),
          paned_(Gtk::ORIENTATION_HORIZONTAL),
          sidebar_(),
          controls_(Gtk::ORIENTATION_VERTICAL, 12),
          preview_panel_(Gtk::ORIENTATION_VERTICAL, 12),
          source_info_("No media loaded"),
          image_(),
          playback_(Gtk::ORIENTATION_HORIZONTAL, 10),
          timeline_row_(Gtk::ORIENTATION_HORIZONTAL, 8),
          footer_(Gtk::ORIENTATION_HORIZONTAL, 10),
          progress_(),
          cancel_button_("Cancel"),
          speed_scale_(Gtk::ORIENTATION_HORIZONTAL),
          effect_scale_(Gtk::ORIENTATION_HORIZONTAL) {
        settings_ = load_settings();
        set_title("TimeLapse");
        set_default_size(1120, 780);
        set_size_request(860, 620);
        set_border_width(0);
        set_position(Gtk::WIN_POS_CENTER);
        if (settings_.dark_theme) {
            Gtk::Settings::get_default()->property_gtk_application_prefer_dark_theme() = true;
        }
        build_header();
        build_content();
        dispatcher_.connect(sigc::mem_fun(*this, &TimeLapseWindow::on_dispatch));
        signal_delete_event().connect(
            sigc::mem_fun(*this, &TimeLapseWindow::on_delete_event), false);
    }

    ~TimeLapseWindow() override {
        cancel_requested_.store(true);
        stop_player();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

private:
    void build_header() {
        header_.set_show_close_button(true);
        header_.set_title("TimeLapse");
        header_.set_subtitle("Create a time-lapse from video or photos");
        set_titlebar(header_);

        auto* open = Gtk::manage(new Gtk::Button("Open video"));
        open->set_image_from_icon_name("folder-open-symbolic", Gtk::ICON_SIZE_BUTTON);
        open->set_always_show_image(true);
        open->signal_clicked().connect(sigc::mem_fun(*this, &TimeLapseWindow::choose_video));
        header_.pack_start(*open);
        open_button_ = open;

        auto* save = Gtk::manage(new Gtk::Button("Save video"));
        save->set_image_from_icon_name("document-save-symbolic", Gtk::ICON_SIZE_BUTTON);
        save->set_always_show_image(true);
        save->signal_clicked().connect(sigc::mem_fun(*this, &TimeLapseWindow::save_video));
        header_.pack_end(*save);
        save_button_ = save;

        auto* menu_button = Gtk::manage(new Gtk::MenuButton());
        menu_button->set_image_from_icon_name("open-menu-symbolic", Gtk::ICON_SIZE_BUTTON);
        menu_button->set_tooltip_text("More actions");
        auto* menu = Gtk::manage(new Gtk::Menu());
        append_menu_item(*menu, "Open photos…", sigc::mem_fun(*this, &TimeLapseWindow::choose_photos));
        append_menu_item(*menu, "Open images folder…", sigc::mem_fun(*this, &TimeLapseWindow::choose_folder));
        append_menu_item(*menu, "Save last frame as photo", sigc::mem_fun(*this, &TimeLapseWindow::save_photo));
        append_menu_item(*menu, "Settings…", sigc::mem_fun(*this, &TimeLapseWindow::show_settings));
        menu->show_all();
        menu_button->set_popup(*menu);
        header_.pack_end(*menu_button);
        menu_button_ = menu_button;
    }

    void append_menu_item(
        Gtk::Menu& menu,
        const Glib::ustring& label,
        const sigc::slot<void()>& callback) {
        auto* item = Gtk::manage(new Gtk::MenuItem(label));
        item->signal_activate().connect(callback);
        menu.append(*item);
    }

    void build_content() {
        add(root_);
        paned_.set_position(350);
        root_.pack_start(paned_, Gtk::PACK_EXPAND_WIDGET);

        sidebar_.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        sidebar_.set_size_request(320, -1);
        sidebar_.add(controls_);
        controls_.set_margin_start(18);
        controls_.set_margin_end(18);
        controls_.set_margin_top(18);
        controls_.set_margin_bottom(18);
        build_controls();
        paned_.pack1(sidebar_, false, false);

        preview_panel_.set_margin_start(18);
        preview_panel_.set_margin_end(18);
        preview_panel_.set_margin_top(18);
        preview_panel_.set_margin_bottom(18);
        source_info_.set_xalign(0.0F);
        source_info_.get_style_context()->add_class("dim-label");
        preview_panel_.pack_start(source_info_, Gtk::PACK_SHRINK);
        image_.set_size_request(440, 340);
        image_.set_halign(Gtk::ALIGN_CENTER);
        image_.set_valign(Gtk::ALIGN_CENTER);
        image_.set_hexpand(true);
        image_.set_vexpand(true);
        image_.set_tooltip_text("Open a video or photos to preview the first frame.");
        preview_panel_.pack_start(image_, Gtk::PACK_EXPAND_WIDGET);
        playback_.set_halign(Gtk::ALIGN_CENTER);
        play_original_button_.set_label("Play original");
        play_generated_button_.set_label("Play result");
        stop_button_.set_label("Stop");
        play_original_button_.set_image_from_icon_name(
            "media-playback-start-symbolic", Gtk::ICON_SIZE_BUTTON);
        play_generated_button_.set_image_from_icon_name(
            "media-playback-start-symbolic", Gtk::ICON_SIZE_BUTTON);
        stop_button_.set_image_from_icon_name(
            "media-playback-stop-symbolic", Gtk::ICON_SIZE_BUTTON);
        play_original_button_.set_always_show_image(true);
        play_generated_button_.set_always_show_image(true);
        stop_button_.set_always_show_image(true);
        play_original_button_.signal_clicked().connect(sigc::mem_fun(*this, &TimeLapseWindow::play_original));
        play_generated_button_.signal_clicked().connect(sigc::mem_fun(*this, &TimeLapseWindow::play_generated));
        stop_button_.signal_clicked().connect(sigc::mem_fun(*this, &TimeLapseWindow::stop_player));
        playback_.pack_start(play_original_button_, Gtk::PACK_SHRINK);
        playback_.pack_start(play_generated_button_, Gtk::PACK_SHRINK);
        playback_.pack_start(stop_button_, Gtk::PACK_SHRINK);
        preview_panel_.pack_start(playback_, Gtk::PACK_SHRINK);
        timeline_.set_hexpand(true);
        timeline_.set_tooltip_text("Playback position");
        timeline_row_.pack_start(timeline_, Gtk::PACK_EXPAND_WIDGET);
        timeline_row_.pack_start(timeline_time_, Gtk::PACK_SHRINK);
        preview_panel_.pack_start(timeline_row_, Gtk::PACK_SHRINK);
        set_timeline(0.0, 0.0);
        paned_.pack2(preview_panel_, true, false);

        status_.set_text("Ready");
        status_.set_xalign(0.0F);
        footer_.set_margin_start(18);
        footer_.set_margin_end(18);
        footer_.set_margin_top(8);
        footer_.set_margin_bottom(8);
        footer_.pack_start(status_, Gtk::PACK_SHRINK);
        progress_.set_show_text(true);
        footer_.pack_start(progress_, Gtk::PACK_EXPAND_WIDGET);
        cancel_button_.signal_clicked().connect([this] { cancel_requested_.store(true); });
        footer_.pack_start(cancel_button_, Gtk::PACK_SHRINK);
        root_.pack_end(footer_, Gtk::PACK_SHRINK);
        show_all_children();
        progress_.hide();
        cancel_button_.hide();
        update_controls();
    }

    Gtk::Label* add_section(const Glib::ustring& label) {
        auto* heading = Gtk::manage(new Gtk::Label(label));
        heading->set_xalign(0.0F);
        heading->set_markup("<b>" + label + "</b>");
        controls_.pack_start(*heading, Gtk::PACK_SHRINK);
        return heading;
    }

    void add_separator() {
        auto* separator = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL));
        controls_.pack_start(*separator, Gtk::PACK_SHRINK);
    }

    void add_labeled(const Glib::ustring& label, Gtk::Widget& child) {
        auto* row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6));
        auto* title = Gtk::manage(new Gtk::Label(label));
        title->set_xalign(0.0F);
        row->pack_start(*title, Gtk::PACK_SHRINK);
        row->pack_start(child, Gtk::PACK_SHRINK);
        controls_.pack_start(*row, Gtk::PACK_SHRINK);
    }

    void build_controls() {
        add_section("SOURCE");
        input_status_.set_text("Choose a video or images to begin.");
        input_status_.set_xalign(0.0F);
        input_status_.set_line_wrap(true);
        controls_.pack_start(input_status_, Gtk::PACK_SHRINK);
        add_separator();
        add_section("PROCESSING");

        for (auto* skip : {&skip_start_, &skip_end_}) {
            skip->set_range(0.0, 1000000.0);
            skip->set_increments(0.1, 1.0);
            skip->set_digits(1);
            skip->set_numeric(true);
            skip->signal_value_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));
        }
        add_labeled("Skip at start (seconds)", skip_start_);
        add_labeled("Skip at end (seconds)", skip_end_);

        speed_scale_.set_range(1.0, 20.0);
        speed_scale_.set_increments(1.0, 1.0);
        speed_scale_.set_value(1.0);
        speed_scale_.set_draw_value(false);
        speed_scale_.set_hexpand(true);
        speed_value_.set_width_chars(5);
        auto* speed_row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
        speed_row->pack_start(speed_scale_, Gtk::PACK_EXPAND_WIDGET);
        speed_row->pack_start(speed_value_, Gtk::PACK_SHRINK);
        add_labeled("Speed", *speed_row);
        speed_scale_.signal_value_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));

        auto* align_row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
        align_switch_.property_active().signal_changed().connect(
            sigc::mem_fun(*this, &TimeLapseWindow::update_controls));
        align_row->pack_start(align_switch_, Gtk::PACK_SHRINK);
        auto* align_label = Gtk::manage(new Gtk::Label("Align frames"));
        align_label->set_xalign(0.0F);
        align_row->pack_start(*align_label, Gtk::PACK_EXPAND_WIDGET);
        mask_button_ = Gtk::manage(new Gtk::Button());
        mask_button_->set_image_from_icon_name("document-edit-symbolic", Gtk::ICON_SIZE_BUTTON);
        mask_button_->set_always_show_image(true);
        mask_button_->set_tooltip_text("Edit alignment mask");
        mask_button_->signal_clicked().connect(sigc::mem_fun(*this, &TimeLapseWindow::edit_mask));
        align_row->pack_end(*mask_button_, Gtk::PACK_SHRINK);
        controls_.pack_start(*align_row, Gtk::PACK_SHRINK);

        for (int index = 0; index < 15; ++index) {
            effect_combo_.append(timelapse::effect_name(timelapse::effect_from_index(index)));
        }
        effect_combo_.set_active(0);
        effect_combo_.signal_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));
        add_labeled("Effect", effect_combo_);

        effect_scale_.set_range(2.0, 20.0);
        effect_scale_.set_increments(1.0, 1.0);
        effect_scale_.set_value(2.0);
        effect_scale_.set_draw_value(false);
        effect_scale_.set_hexpand(true);
        effect_value_.set_width_chars(5);
        auto* effect_row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
        effect_row->pack_start(effect_scale_, Gtk::PACK_EXPAND_WIDGET);
        effect_row->pack_start(effect_value_, Gtk::PACK_SHRINK);
        add_labeled("Effect size", *effect_row);
        effect_scale_.signal_value_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));

        for (const int fps : kFpsValues) {
            fps_combo_.append(std::to_string(fps));
        }
        fps_combo_.set_active(5);
        fps_combo_.signal_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));
        add_labeled("Output FPS", fps_combo_);

        for (const auto* duration : {"All frames", "1 second", "2 seconds", "3 seconds", "4 seconds", "5 seconds"}) {
            duration_combo_.append(duration);
        }
        duration_combo_.set_active(0);
        duration_combo_.signal_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));
        add_labeled("Duration", duration_combo_);

        for (const auto* orientation : {"Auto", "Landscape", "Portrait"}) {
            orientation_combo_.append(orientation);
        }
        orientation_combo_.set_active(0);
        orientation_combo_.signal_changed().connect(sigc::mem_fun(*this, &TimeLapseWindow::update_controls));
        add_labeled("Orientation", orientation_combo_);
    }

    timelapse::Options options() const {
        timelapse::Options result;
        result.speed = static_cast<int>(speed_scale_.get_value());
        result.effect = timelapse::effect_from_index(effect_combo_.get_active_row_number());
        result.effect_size = static_cast<int>(effect_scale_.get_value());
        result.fps = std::stoi(fps_combo_.get_active_text());
        result.duration_seconds = std::max(0, duration_combo_.get_active_row_number());
        result.skip_start_seconds = skip_start_.get_value();
        result.skip_end_seconds = skip_end_.get_value();
        result.orientation = orientation_combo_.get_active_row_number();
        result.align = align_switch_.get_active();
        result.crop = settings_.crop;
        result.encode_4k = settings_.encode_4k;
        result.h265 = settings_.h265;
        result.jpeg_quality = settings_.jpeg_quality;
        result.align_mask = align_mask_;
        return result;
    }

    void update_controls() {
        const bool loaded = source_.has_value();
        const bool busy = busy_;
        speed_value_.set_text(std::to_string(static_cast<int>(speed_scale_.get_value())) + "×");
        effect_value_.set_text(std::to_string(static_cast<int>(effect_scale_.get_value())) + "×");
        const int effect = effect_combo_.get_active_row_number();
        const bool has_effect_size = effect != 0 && effect != 2 && effect != 4 &&
            effect != 6 && effect != 8 && effect != 10 && effect != 14;
        speed_scale_.set_sensitive(loaded && !busy);
        effect_combo_.set_sensitive(loaded && !busy);
        effect_scale_.set_sensitive(loaded && !busy && has_effect_size);
        fps_combo_.set_sensitive(loaded && !busy);
        duration_combo_.set_sensitive(loaded && !busy);
        skip_start_.set_sensitive(loaded && source_->is_video && !busy);
        skip_end_.set_sensitive(loaded && source_->is_video && !busy);
        orientation_combo_.set_sensitive(loaded && !busy);
        align_switch_.set_sensitive(loaded && !busy);
        mask_button_->set_sensitive(loaded && !busy && align_switch_.get_active());
        play_original_button_.set_sensitive(loaded && source_->is_video && !busy);
        play_generated_button_.set_sensitive(loaded && !busy);
        stop_button_.set_sensitive(playing_);
        open_button_->set_sensitive(!busy);
        menu_button_->set_sensitive(!busy);
        const bool has_saved_output = source_.has_value() && !generated_path_.empty() &&
            generated_signature_ == options_signature(*source_, options(), mask_revision_) &&
            std::filesystem::exists(generated_path_);
        save_button_->set_sensitive(loaded && has_saved_output && !busy);
    }

    void show_error(const Glib::ustring& title, const Glib::ustring& message) {
        Gtk::MessageDialog dialog(*this, title, false, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_CLOSE, true);
        dialog.set_secondary_text(message);
        dialog.run();
    }

    void show_info(const Glib::ustring& title, const Glib::ustring& message) {
        Gtk::MessageDialog dialog(*this, title, false, Gtk::MESSAGE_INFO, Gtk::BUTTONS_CLOSE, true);
        dialog.set_secondary_text(message);
        dialog.run();
    }

    void choose_file(
        const Glib::ustring& title,
        Gtk::FileChooserAction action,
        bool multiple,
        const std::function<void(const std::vector<std::filesystem::path>&)>& callback) {
        Gtk::FileChooserDialog dialog(*this, title, action);
        dialog.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
        dialog.add_button("_Open", Gtk::RESPONSE_ACCEPT);
        dialog.set_select_multiple(multiple);
        if (action == Gtk::FILE_CHOOSER_ACTION_OPEN) {
            auto filter = Gtk::FileFilter::create();
            filter->set_name("Video and image files");
            for (const auto* pattern : {
                     "*.3gp", "*.avi", "*.bmp", "*.gif", "*.jpeg", "*.jpg", "*.m4v",
                     "*.mkv", "*.mov", "*.mp4", "*.mpeg", "*.mpg", "*.png", "*.tif",
                     "*.tiff", "*.webm", "*.webp", "*.wmv"}) {
                filter->add_pattern(pattern);
            }
            dialog.add_filter(filter);
            auto all_files = Gtk::FileFilter::create();
            all_files->set_name("All files");
            all_files->add_pattern("*");
            dialog.add_filter(all_files);
        }
        if (dialog.run() == Gtk::RESPONSE_ACCEPT) {
            std::vector<std::filesystem::path> paths;
            for (const auto& filename : dialog.get_filenames()) {
                paths.emplace_back(filename);
            }
            if (!paths.empty()) {
                callback(paths);
            }
        }
    }

    void choose_video() {
        choose_file(
            "Select a video", Gtk::FILE_CHOOSER_ACTION_OPEN, false,
            [this](const auto& paths) { load_source(paths); });
    }

    void choose_photos() {
        choose_file(
            "Select photos", Gtk::FILE_CHOOSER_ACTION_OPEN, true,
            [this](const auto& paths) { load_source(paths); });
    }

    void choose_folder() {
        choose_file(
            "Select an images folder", Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER, false,
            [this](const auto& paths) { load_source(paths); });
    }

    void load_source(const std::vector<std::filesystem::path>& paths) {
        stop_player();
        status_.set_text("Loading media…");
        open_button_->set_sensitive(false);
        menu_button_->set_sensitive(false);
        start_worker([this, paths] {
            try {
                auto loaded = timelapse::open_source(paths);
                auto first = timelapse::first_frame(loaded);
                post([this, loaded = std::move(loaded), first = std::move(first)]() mutable {
                    busy_ = false;
                    progress_.hide();
                    cancel_button_.hide();
                    source_ = std::move(loaded);
                    first_frame_ = std::move(first);
                    align_mask_.release();
                    ++mask_revision_;
                    generated_path_.clear();
                    generated_signature_.clear();
                    skip_start_.set_value(0.0);
                    skip_end_.set_value(0.0);
                    set_timeline(0.0, 0.0);
                    int fps_index = 0;
                    for (int index = 0; index < static_cast<int>(kFpsValues.size()); ++index) {
                        if (kFpsValues[static_cast<size_t>(index)] <= source_->fps) {
                            fps_index = index;
                        }
                    }
                    fps_combo_.set_active(fps_index);
                    static_preview_ = pixbuf_from_mat(first_frame_);
                    image_.set(static_preview_);
                    const std::string media = source_->is_video
                        ? "Video"
                        : std::to_string(source_->frame_count) + " photos";
                    input_status_.set_text(
                        media + " · " + std::to_string(source_->frame_count) + " frames");
                    source_info_.set_text(
                        std::to_string(source_->width) + " × " + std::to_string(source_->height) +
                        "   ·   " + std::to_string(source_->fps) + " FPS   ·   " + source_->name);
                    status_.set_text("Ready");
                    update_controls();
                });
            } catch (const std::exception& error) {
                post([this, message = std::string(error.what())] {
                    busy_ = false;
                    progress_.hide();
                    cancel_button_.hide();
                    status_.set_text("Could not open media");
                    show_error("Could not open media", message);
                    update_controls();
                });
            }
        });
    }

    void edit_mask() {
        if (first_frame_.empty()) {
            return;
        }
        MaskEditor dialog(*this, first_frame_, align_mask_);
        const int response = dialog.run();
        if (response == Gtk::RESPONSE_OK) {
            align_mask_ = dialog.mask();
            ++mask_revision_;
        }
        update_controls();
    }

    void show_settings() {
        Gtk::Dialog dialog("Settings", *this, true);
        dialog.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
        dialog.add_button("_Save", Gtk::RESPONSE_OK);
        auto* content = dialog.get_content_area();
        content->set_spacing(12);
        content->set_margin_start(20);
        content->set_margin_end(20);
        content->set_margin_top(16);
        content->set_margin_bottom(16);
        Gtk::ComboBoxText encoder;
        encoder.append("H.264 (compatible)");
        encoder.append("H.265 (HEVC)");
        encoder.set_active(settings_.h265 ? 1 : 0);
        Gtk::CheckButton crop("Crop to fill (trim borders)");
        crop.set_active(settings_.crop);
        Gtk::CheckButton four_k("Encode at 4K resolution");
        four_k.set_active(settings_.encode_4k);
        Gtk::CheckButton dark_theme("Prefer dark theme");
        dark_theme.set_active(settings_.dark_theme);
        Gtk::Scale quality(Gtk::ORIENTATION_HORIZONTAL);
        quality.set_range(60, 100);
        quality.set_increments(1, 5);
        quality.set_value(settings_.jpeg_quality);
        quality.set_hexpand(true);
        auto* encoder_label = Gtk::manage(new Gtk::Label("Video encoder"));
        encoder_label->set_xalign(0.0F);
        auto* quality_label = Gtk::manage(new Gtk::Label("JPEG quality"));
        quality_label->set_xalign(0.0F);
        content->pack_start(*encoder_label, Gtk::PACK_SHRINK);
        content->pack_start(encoder, Gtk::PACK_SHRINK);
        content->pack_start(crop, Gtk::PACK_SHRINK);
        content->pack_start(four_k, Gtk::PACK_SHRINK);
        content->pack_start(dark_theme, Gtk::PACK_SHRINK);
        content->pack_start(*quality_label, Gtk::PACK_SHRINK);
        content->pack_start(quality, Gtk::PACK_SHRINK);
        dialog.show_all_children();
        if (dialog.run() == Gtk::RESPONSE_OK) {
            settings_.h265 = encoder.get_active_row_number() == 1;
            settings_.crop = crop.get_active();
            settings_.encode_4k = four_k.get_active();
            settings_.dark_theme = dark_theme.get_active();
            settings_.jpeg_quality = static_cast<int>(quality.get_value());
            Gtk::Settings::get_default()->property_gtk_application_prefer_dark_theme() =
                settings_.dark_theme;
            try {
                save_settings(settings_);
            } catch (const std::exception& error) {
                show_error("Could not save settings", error.what());
            }
        }
        update_controls();
    }

    void start_worker(std::function<void()> operation) {
        if (worker_.joinable()) {
            worker_.join();
        }
        busy_ = true;
        cancel_requested_.store(false);
        progress_.set_fraction(0.0);
        progress_.set_text("Starting…");
        progress_.show();
        cancel_button_.show();
        update_controls();
        worker_ = std::thread([operation = std::move(operation)] { operation(); });
    }

    void post(std::function<void()> callback) {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            callbacks_.push_back(std::move(callback));
        }
        dispatcher_.emit();
    }

    void on_dispatch() {
        std::vector<std::function<void()>> callbacks;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            callbacks.swap(callbacks_);
        }
        for (auto& callback : callbacks) {
            callback();
        }
        update_controls();
    }

    void start_generation(bool photo, bool play_when_done) {
        if (!source_.has_value() || busy_) {
            return;
        }
        const auto input = *source_;
        const auto current_options = options();
        const auto signature = options_signature(input, current_options, mask_revision_);
        start_worker([this, input, current_options, signature, photo, play_when_done] {
            std::filesystem::path temporary;
            try {
                const auto output = timelapse::default_output_path(input, photo);
                temporary = output.parent_path() /
                    ("." + output.stem().string() + ".working" +
                     std::to_string(getpid()) + output.extension().string());
                if (photo) {
                    timelapse::generate_photo(
                        input,
                        current_options,
                        temporary,
                        [this] { return cancel_requested_.load(); },
                        [this](int current, int total) { report_progress(current, total); });
                } else {
                    timelapse::generate_video(
                        input,
                        current_options,
                        temporary,
                        [this] { return cancel_requested_.load(); },
                        [this](int current, int total) { report_progress(current, total); });
                }
                std::filesystem::rename(temporary, output);
                post([this, output, photo, play_when_done, signature] {
                    busy_ = false;
                    progress_.hide();
                    cancel_button_.hide();
                    status_.set_text("Saved: " + output.string());
                    if (!photo) {
                        generated_path_ = output;
                        generated_signature_ = signature;
                    }
                    update_controls();
                    if (play_when_done && !photo) {
                        start_player(output);
                    } else if (photo) {
                        show_info("Photo saved", output.string());
                    }
                });
            } catch (const std::exception& error) {
                const std::string message = error.what();
                const bool cancelled = cancel_requested_.load() ||
                    message == "Generation cancelled.";
                post([this, message, cancelled] {
                    busy_ = false;
                    progress_.hide();
                    cancel_button_.hide();
                    status_.set_text(cancelled ? "Generation cancelled" : "Generation failed");
                    if (!cancelled) {
                        show_error("Could not generate output", message);
                    }
                    update_controls();
                });
                if (!temporary.empty()) {
                    std::error_code error_code;
                    std::filesystem::remove(temporary, error_code);
                }
            }
        });
        status_.set_text(photo ? "Generating photo…" : "Generating video…");
    }

    void report_progress(int current, int total) {
        const double fraction = total > 0
            ? std::clamp(static_cast<double>(current) / total, 0.0, 1.0)
            : 0.0;
        post([this, current, total, fraction] {
            progress_.set_fraction(fraction);
            progress_.set_text(
                std::to_string(current) + " / " + std::to_string(total) + " frames");
        });
    }

    void save_video() {
        if (!source_.has_value()) {
            return;
        }
        if (!generated_path_.empty() &&
            generated_signature_ == options_signature(*source_, options(), mask_revision_) &&
            std::filesystem::exists(generated_path_)) {
            show_info("Video saved", generated_path_.string());
            return;
        }
        start_generation(false, false);
    }

    void save_photo() {
        start_generation(true, false);
    }

    void play_original() {
        if (source_.has_value() && source_->is_video) {
            start_player(source_->paths.front());
        }
    }

    void play_generated() {
        if (!source_.has_value()) {
            return;
        }
        if (!generated_path_.empty() &&
            generated_signature_ == options_signature(*source_, options(), mask_revision_) &&
            std::filesystem::exists(generated_path_)) {
            start_player(generated_path_);
        } else {
            start_generation(false, true);
        }
    }

    void set_timeline(double position, double duration) {
        if (std::isfinite(duration) && duration > 0.0) {
            position = std::clamp(position, 0.0, duration);
            timeline_.set_fraction(position / duration);
            timeline_time_.set_text(format_time(position) + " / " + format_time(duration));
        } else {
            timeline_.set_fraction(0.0);
            timeline_time_.set_text(format_time(position) + " / --:--");
        }
    }

    void start_player(const std::filesystem::path& path) {
        stop_player();
        playback_cancelled_.store(false);
        const unsigned int playback_id = ++playback_generation_;
        playing_ = true;
        status_.set_text("Starting playback: " + path.filename().string());
        update_controls();
        player_thread_ = std::thread([this, path, playback_id] {
            try {
                cv::VideoCapture capture;
                bool opened = false;
                try {
                    opened = capture.open(
                        path.string(),
                        cv::CAP_FFMPEG,
                        {cv::CAP_PROP_HW_ACCELERATION, cv::VIDEO_ACCELERATION_ANY});
                } catch (const cv::Exception&) {
                    capture.release();
                }
                if (!opened) {
                    capture.release();
                    opened = capture.open(path.string());
                }
                if (!opened) {
                    throw std::runtime_error("OpenCV could not open this video.");
                }

                double fps = capture.get(cv::CAP_PROP_FPS);
                if (!std::isfinite(fps) || fps <= 0.0) {
                    fps = 30.0;
                }
                const double frame_count = capture.get(cv::CAP_PROP_FRAME_COUNT);
                const double duration = std::isfinite(frame_count) && frame_count > 0.0
                    ? frame_count / fps : 0.0;
                post([this, playback_id, duration] {
                    if (playing_ && playback_generation_ == playback_id) {
                        set_timeline(0.0, duration);
                    }
                });
                const int display_step = std::max(1, static_cast<int>(std::ceil(fps / 60.0)));
                const auto frame_delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(1.0 / fps));
                auto next_frame = std::chrono::steady_clock::now();
                int frame_index = 0;
                while (!playback_cancelled_.load()) {
                    cv::Mat frame;
                    if (!capture.read(frame) || frame.empty()) {
                        break;
                    }
                    const double position = frame_index / fps;
                    if (frame_index++ % display_step == 0) {
                        cv::Mat preview_frame;
                        const double scale = std::min(
                            1.0,
                            std::min(800.0 / frame.cols, 620.0 / frame.rows));
                        if (scale < 1.0) {
                            cv::resize(
                                frame,
                                preview_frame,
                                cv::Size(
                                    std::max(1, cvRound(frame.cols * scale)),
                                    std::max(1, cvRound(frame.rows * scale))),
                                0,
                                0,
                                cv::INTER_AREA);
                        } else {
                            preview_frame = frame;
                        }
                        post([this, playback_id, position, duration, frame = std::move(preview_frame)] {
                            if (playing_ && playback_generation_ == playback_id) {
                                image_.set(pixbuf_from_mat(frame));
                                set_timeline(position, duration);
                            }
                        });
                    }
                    next_frame += frame_delay;
                    while (!playback_cancelled_.load() &&
                           std::chrono::steady_clock::now() < next_frame) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                    if (next_frame < std::chrono::steady_clock::now()) {
                        next_frame = std::chrono::steady_clock::now();
                    }
                }
                capture.release();
                if (!playback_cancelled_.load()) {
                    post([this, playback_id, duration, position = frame_index / fps] {
                        if (playback_generation_ == playback_id) {
                            playing_ = false;
                            set_timeline(duration > 0.0 ? duration : position, duration);
                            if (static_preview_) {
                                image_.set(static_preview_);
                            }
                            status_.set_text("Playback finished");
                            update_controls();
                        }
                    });
                }
            } catch (const std::exception& error) {
                post([this, playback_id, message = std::string(error.what())] {
                    if (playback_generation_ == playback_id) {
                        playing_ = false;
                        set_timeline(0.0, 0.0);
                        if (static_preview_) {
                            image_.set(static_preview_);
                        }
                        status_.set_text("Playback stopped");
                        show_error("Could not play media", message);
                        update_controls();
                    }
                });
            }
        });
    }

    void stop_player() {
        ++playback_generation_;
        playback_cancelled_.store(true);
        if (player_thread_.joinable() &&
            player_thread_.get_id() != std::this_thread::get_id()) {
            player_thread_.join();
        }
        const bool was_playing = playing_;
        playing_ = false;
        set_timeline(0.0, 0.0);
        if (static_preview_) {
            image_.set(static_preview_);
        }
        if (was_playing) {
            status_.set_text("Ready");
        }
        update_controls();
    }

    bool on_delete_event(GdkEventAny*) {
        cancel_requested_.store(true);
        stop_player();
        if (worker_.joinable()) {
            worker_.join();
        }
        return false;
    }

    Gtk::HeaderBar header_;
    Gtk::Box root_;
    Gtk::Paned paned_;
    Gtk::ScrolledWindow sidebar_;
    Gtk::Box controls_;
    Gtk::Box preview_panel_;
    Gtk::Label source_info_;
    Gtk::Image image_;
    Gtk::Box playback_;
    Gtk::Button play_original_button_;
    Gtk::Button play_generated_button_;
    Gtk::Button stop_button_;
    Gtk::Box timeline_row_;
    Gtk::ProgressBar timeline_;
    Gtk::Label timeline_time_;
    Gtk::Box footer_;
    Gtk::Label status_;
    Gtk::ProgressBar progress_;
    Gtk::Button cancel_button_;
    Gtk::Switch align_switch_;
    Gtk::SpinButton skip_start_;
    Gtk::SpinButton skip_end_;
    Gtk::Scale speed_scale_;
    Gtk::Label speed_value_;
    Gtk::ComboBoxText effect_combo_;
    Gtk::Scale effect_scale_;
    Gtk::Label effect_value_;
    Gtk::ComboBoxText fps_combo_;
    Gtk::ComboBoxText duration_combo_;
    Gtk::ComboBoxText orientation_combo_;
    Gtk::Label input_status_;
    Gtk::Button* open_button_ = nullptr;
    Gtk::Button* save_button_ = nullptr;
    Gtk::Button* mask_button_ = nullptr;
    Gtk::MenuButton* menu_button_ = nullptr;
    AppSettings settings_;
    std::optional<timelapse::Source> source_;
    cv::Mat first_frame_;
    cv::Mat align_mask_;
    unsigned int mask_revision_ = 0;
    std::filesystem::path generated_path_;
    std::string generated_signature_;
    std::atomic<bool> cancel_requested_ = false;
    std::atomic<bool> playback_cancelled_ = false;
    bool busy_ = false;
    Glib::Dispatcher dispatcher_;
    std::mutex queue_mutex_;
    std::vector<std::function<void()>> callbacks_;
    std::thread worker_;
    std::thread player_thread_;
    Glib::RefPtr<Gdk::Pixbuf> static_preview_;
    unsigned int playback_generation_ = 0;
    bool playing_ = false;
};

}  // namespace

int main(int argc, char* argv[]) {
    if (argc > 1) {
        return run_command_line(argc, argv);
    }
    auto application = Gtk::Application::create(
        argc, argv, "com.dan.timelapse.desktop", Gio::APPLICATION_FLAGS_NONE);
    TimeLapseWindow window;
    return application->run(window);
}
