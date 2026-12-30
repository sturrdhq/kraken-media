# media

FFmpeg C library wrapper for Kraken (`libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`) — media probing, streaming video decoding and scaling, RGBA video encoding, audio decoding and resampling, WAV writing, and lossless container remuxing.

## Prerequisites

- **macOS (Homebrew):** `brew install ffmpeg`
- **Linux:** `sudo apt install libavformat-dev libavcodec-dev libswscale-dev libswresample-dev libavutil-dev`

On Apple Silicon macOS with Homebrew, pass `CPATH=/opt/homebrew/include LIBRARY_PATH=/opt/homebrew/lib` when building or testing.

## Quick start

```kraken
import "media"

fn main() fails str {
    let info = try media.probe("movie.mp4")
    print(info.format, info.duration_sec)

    // Extract a single RGBA8 frame at 2.5 seconds
    let frame = try media.extract_frame("movie.mp4", 2.5)
    print(frame.width, frame.height, frame.rgba.len())

    // Encode RGBA frames directly to MP4
    let mut w = try media.create_video("out.mp4", 320, 240, 30)
    let red = media.solid_rgba(320, 240, 255u8, 91u8, 58u8)
    for _ in 0..30 {
        try w.write_rgba(&red)
    }
    try w.finish()
}
```

## Run tests and demo

```sh
CPATH=/opt/homebrew/include LIBRARY_PATH=/opt/homebrew/lib kraken test
CPATH=/opt/homebrew/include LIBRARY_PATH=/opt/homebrew/lib kraken run
```
