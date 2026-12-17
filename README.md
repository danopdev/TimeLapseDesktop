# TimeLapse Desktop

A GTK3 Linux desktop edition of the Android TimeLapse app, written in C++17 with gtkmm 3. It creates time-lapse videos from a video or a series of photos and includes frame sampling, blending effects, output FPS and duration controls, orientation, translation alignment with an editable exclusion mask, in-app playback, and photo/video export. Playback requests OpenCV hardware decoding when available and falls back to software decoding.

## Requirements

- C++17 compiler and CMake
- gtkmm 3 development headers
- OpenCV development libraries (`core`, `imgproc`, `imgcodecs`, `video`, `videoio`) with FFmpeg video I/O support

On Debian/Ubuntu:

```sh
sudo apt install build-essential cmake libgtkmm-3.0-dev libopencv-dev ffmpeg
```

## Build and run

Build a release version in one command:

```sh
./build-release.sh
```

The executable will be at `build/release/timelapse`. Set `BUILD_DIR` to use a different build directory.
The release script compiles both C++ source files directly into the app executable.

For a debug build:

```sh
cmake -S . -B build
cmake --build build -j
./build/timelapse
```

Use **Open video** to choose a video. The menu provides multiple-photo and image-folder selection, saving the last processed frame, and settings including a dark-theme preference. Dark theme is enabled by default; turn off **Prefer dark theme** in Settings to use the system GTK theme. Image sequences are sorted by filename. Generated videos and photos are saved under `~/Videos/TimeLapse` and `~/Pictures/TimeLapse`.

The timeline below the player shows the position and duration of the original or generated video. For video sources, **Skip at start** and **Skip at end** exclude seconds from the source before processing; both default to zero. The skips apply to video and photo export, and must leave at least one frame. The Duration setting limits the remaining input starting after the initial skip.

### Command-line mode

Pass options to run video generation without opening the GUI:

```sh
./build/release/timelapse \
  --input input.mp4 \
  --filter average \
  --filter-param 5 \
  --speed 2 \
  --trim-start 3.5 \
  --trim-end 2
```

`--input` accepts a video or image folder. Filters are `none`, `average`, `endless-average`, `average-weighted-for-last`, `endless-average-weighted-for-last`, `average-weighted-for-light`, `endless-average-weighted-for-light`, `lightest-pixels`, `endless-lightest-pixels`, `add`, `endless-add`, `hdr`, `transition`, `darkest-pixels`, and `endless-darkest-pixels`. Filter size and speed must be from 2-20 and 1-20 respectively; trim values are non-negative seconds.

Use `--output FILE` to choose the output path. Without it, the video is written to the current directory with the source name and processing parameters in its filename; a counter is added to avoid existing files. If an explicit output already exists, the command asks before replacing it; `--force` skips the prompt and overwrites. Use `--help` to see all options.

In the alignment mask editor, red areas are included for alignment: left-drag to add and right-drag to erase. Adjust the brush size with the slider; its size is measured in screen pixels and stays the same when zooming. **Clear all** removes the custom mask and uses the full frame; **Set all** selects the entire image. Use the zoom controls or scrollbars to inspect details.
