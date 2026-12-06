# NVIDIA Video Codec SDK header

`nvEncodeAPI.h`, NVENC API 12.0, from NVIDIA's Video Codec SDK (the same header ships in FFmpeg's nv-codec-headers).
NVIDIA publishes this header under the MIT license; the notice is at the top of the file and must stay there.

Only the header is in the repository. The encoder itself (`nvEncodeAPI64.dll`) comes with the NVIDIA display driver
and is loaded at run time, so NewLink ships no NVIDIA binary.
