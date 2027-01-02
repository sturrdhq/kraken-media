# media

FFmpeg C library wrapper for Kraken (`libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`) — media probing, streaming video decoding and scaling, RGBA video encoding, audio decoding and resampling, WAV writing, and lossless container remuxing.

## Add to a project

```sh
kraken add github.com/sturrdhq/kraken-media
```

It contains C code, which Kraken can't check, so `kraken add` asks first.

## Prerequisites

- **macOS (Homebrew):** `brew install ffmpeg`
- **Linux:** `sudo apt install libavformat-dev libavcodec-dev libswscale-dev libswresample-dev libavutil-dev`

On a Mac, Kraken finds the Homebrew package by itself.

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

## Good to know

- **Only files.** `http://` addresses and playlists are refused, so that a file from a stranger can't lead FFmpeg to another file or into your network.
- **Limits.** A frame can have up to 100 million pixels. Width and height of a new video have to be even.
- **One frame from the middle.** `extract_frame`, or `next_frame_from` on a reader, skips the frames before it without turning them into RGBA.
- **Long sound.** `decode_audio` keeps everything in memory, about 1.3 GB for an hour of stereo. An `AudioReader` gives it piece by piece.
- **Call `finish`** at the end of a video. Without it, there is no new file, and one that was there before stays. It also tells you if the disk was full.

## Make a video and look at it

```kraken
import "media"
import "std/fs"
import "std/path"

fn main() fails str {
    media.set_quiet(true)
    let dir = try fs.make_temp_dir()
    let mp4_path = path.join(&dir, "demo.mp4")

    let mut w = try media.create_video(&mp4_path, 96, 64, 24)
    for f in 0..12 {
        let r = ((f * 20) % 256) as u8
        let frame = media.solid_rgba(96, 64, r, 90u8, 200u8)
        try w.write_rgba(&frame)
    }
    try w.finish()

    let info = try media.probe(&mp4_path)
    let first = try media.extract_frame(&mp4_path, 0.0)
    print(
        f"kraken-media demo ok: {media.ffmpeg_versions()} | probed {info.format} {first.width}x{first.height} ({info.streams.len()} stream)",
    )
    try fs.remove_all(&dir)
}
```

## Run the tests

```sh
kraken test
```

## License

MIT, see [LICENSE](LICENSE).
