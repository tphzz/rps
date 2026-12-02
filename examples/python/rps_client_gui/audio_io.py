"""Pro-grade WAV I/O, bit-depth conversion, channel adaptation, and live/offline soxr resampling."""

from __future__ import annotations

import array
import struct
from dataclasses import dataclass
from typing import TYPE_CHECKING, BinaryIO

import numpy as np
import soxr

if TYPE_CHECKING:
    from typing_extensions import Self

WAVE_FORMAT_PCM = 0x0001
WAVE_FORMAT_IEEE_FLOAT = 0x0003
WAVE_FORMAT_EXTENSIBLE = 0xFFFE

# Subformat GUIDs inside WAVEFORMATEXTENSIBLE (little-endian binary representation)
_GUID_PCM = bytes.fromhex("0100000000001000800000aa00389b71")
_GUID_IEEE_FLOAT = bytes.fromhex("0300000000001000800000aa00389b71")

OUTPUT_WAV_FORMATS: list[tuple[str, int, str]] = [
    ("24-bit PCM", 24, "pcm"),
    ("16-bit PCM", 16, "pcm"),
    ("32-bit Float", 32, "float"),
    ("32-bit PCM", 32, "pcm"),
]

RESAMPLE_QUALITIES: list[tuple[str, str]] = [
    ("Auto (HQ)", "HQ"),
    ("Auto (VHQ)", "VHQ"),
    ("Auto (MQ)", "MQ"),
    ("Auto (Fast LQ)", "LQ"),
    ("Off (Raw)", "Off"),
]


@dataclass(frozen=True)
class WavInfo:
    path: str
    sample_rate: int
    num_channels: int
    bit_depth: int
    sample_format: str  # "pcm" | "float"
    num_frames: int
    data_offset: int
    data_size: int
    block_align: int

    @property
    def duration_s(self) -> float:
        return self.num_frames / float(self.sample_rate) if self.sample_rate > 0 else 0.0

    @property
    def bitrate_kbps(self) -> float:
        return (self.sample_rate * self.bit_depth * self.num_channels) / 1000.0

    @property
    def format_label(self) -> str:
        suffix = "Float" if self.sample_format == "float" else "PCM"
        return f"{self.bit_depth}-bit {suffix}"

    def summary(self) -> str:
        sr_k = self.sample_rate / 1000.0
        sr_str = f"{sr_k:g} kHz"
        return (
            f"{sr_str} • {self.format_label} • {self.num_channels}ch • "
            f"{self.duration_s:.1f}s ({self.bitrate_kbps:.0f} kbps)"
        )


def probe_wav(path: str) -> WavInfo:
    """Parse a RIFF/WAVE header without loading audio samples.

    Supports PCM (8/16/24/32-bit), IEEE float (32/64-bit), and WAVE_FORMAT_EXTENSIBLE.
    """
    with open(path, "rb") as f:
        header = f.read(12)
        if len(header) < 12:
            raise ValueError("File is too small to be a valid WAV file.")
        riff_id, _riff_size, wave_id = struct.unpack("<4sI4s", header)
        if riff_id != b"RIFF" or wave_id != b"WAVE":
            raise ValueError(f"Not a RIFF/WAVE file (got {riff_id!r}/{wave_id!r}).")

        fmt_parsed = False
        sample_rate = 0
        num_channels = 0
        bit_depth = 0
        sample_format = "pcm"
        block_align = 0
        data_offset = -1
        data_size = 0

        while True:
            chunk_hdr = f.read(8)
            if len(chunk_hdr) < 8:
                break
            chunk_id, chunk_size = struct.unpack("<4sI", chunk_hdr)
            chunk_start = f.tell()

            if chunk_id == b"fmt ":
                fmt_bytes = f.read(chunk_size)
                if len(fmt_bytes) < 16:
                    raise ValueError("Truncated WAV 'fmt ' chunk.")
                audio_fmt, num_channels, sample_rate, _byte_rate, block_align, bit_depth = (
                    struct.unpack_from("<HHIIHH", fmt_bytes, 0)
                )
                if audio_fmt == WAVE_FORMAT_PCM:
                    sample_format = "pcm"
                elif audio_fmt == WAVE_FORMAT_IEEE_FLOAT:
                    sample_format = "float"
                elif audio_fmt == WAVE_FORMAT_EXTENSIBLE:
                    if len(fmt_bytes) < 40:
                        raise ValueError("Truncated WAVE_FORMAT_EXTENSIBLE 'fmt ' chunk.")
                    subformat = fmt_bytes[24:40]
                    if subformat == _GUID_PCM:
                        sample_format = "pcm"
                    elif subformat == _GUID_IEEE_FLOAT:
                        sample_format = "float"
                    else:
                        raise ValueError(f"Unsupported WAVE_FORMAT_EXTENSIBLE subformat: {subformat.hex()}")
                else:
                    raise ValueError(f"Unsupported WAV format tag: 0x{audio_fmt:04X}")
                fmt_parsed = True
            elif chunk_id == b"data":
                data_offset = chunk_start
                data_size = chunk_size
                if fmt_parsed:
                    break
                f.seek(chunk_size, 1)
            else:
                f.seek(chunk_size, 1)

            # RIFF chunks are word-aligned (2 bytes)
            if chunk_size & 1:
                f.seek(1, 1)

    if not fmt_parsed or data_offset < 0:
        raise ValueError("WAV file is missing required 'fmt ' or 'data' chunk.")
    if num_channels <= 0 or sample_rate <= 0 or block_align <= 0:
        raise ValueError(
            f"Invalid WAV metadata: sr={sample_rate}, ch={num_channels}, align={block_align}"
        )
    if sample_format == "pcm" and bit_depth not in (8, 16, 24, 32):
        raise ValueError(f"Unsupported PCM bit depth: {bit_depth}")
    if sample_format == "float" and bit_depth not in (32, 64):
        raise ValueError(f"Unsupported IEEE float bit depth: {bit_depth}")

    num_frames = data_size // block_align
    return WavInfo(
        path=path,
        sample_rate=sample_rate,
        num_channels=num_channels,
        bit_depth=bit_depth,
        sample_format=sample_format,
        num_frames=num_frames,
        data_offset=data_offset,
        data_size=num_frames * block_align,
        block_align=block_align,
    )


def decode_wav_bytes(raw: bytes, info: WavInfo) -> np.ndarray:
    """Decode raw interleaved WAV payload bytes to a float32 array of shape (frames, channels)."""
    usable = (len(raw) // info.block_align) * info.block_align
    if usable <= 0:
        return np.zeros((0, info.num_channels), dtype=np.float32)
    buf = memoryview(raw)[:usable]
    n_frames = usable // info.block_align
    ch = info.num_channels

    if info.sample_format == "pcm":
        if info.bit_depth == 8:
            u8 = np.frombuffer(buf, dtype=np.uint8).astype(np.float32)
            out = (u8 - 128.0) / 128.0
        elif info.bit_depth == 16:
            out = np.frombuffer(buf, dtype="<i2").astype(np.float32) / np.float32(32768.0)
        elif info.bit_depth == 24:
            b = np.frombuffer(buf, dtype=np.uint8).reshape(-1, 3)
            i32 = (
                b[:, 0].astype(np.int32)
                | (b[:, 1].astype(np.int32) << 8)
                | (b[:, 2].astype(np.int32) << 16)
            )
            # Sign-extend 24-bit signed integer into 32-bit signed integer
            i32 = (i32 << 8) >> 8
            out = (i32.astype(np.float64) / 8388608.0).astype(np.float32)
        else:  # 32-bit signed PCM
            out = (np.frombuffer(buf, dtype="<i4").astype(np.float64) / 2147483648.0).astype(np.float32)
    else:  # IEEE float
        if info.bit_depth == 32:
            out = np.frombuffer(buf, dtype="<f4").copy()
        else:  # 64-bit float
            out = np.frombuffer(buf, dtype="<f8").astype(np.float32)

    return np.ascontiguousarray(out.reshape(n_frames, ch), dtype=np.float32)


def read_wav_any(path: str) -> tuple[np.ndarray, WavInfo]:
    """Read an entire WAV file (PCM 8/16/24/32 or IEEE float 32/64) as (frames, ch) float32."""
    info = probe_wav(path)
    with open(path, "rb") as f:
        f.seek(info.data_offset)
        raw = f.read(info.data_size)
    return decode_wav_bytes(raw, info), info


def adapt_channels(frames: np.ndarray, target_channels: int) -> np.ndarray:
    """Adapt a (num_frames, src_channels) float32 array to target_channels cleanly."""
    if frames.ndim == 1:
        frames = frames[:, np.newaxis]
    n_frames, src_ch = frames.shape
    dst_ch = max(1, int(target_channels))
    if src_ch == dst_ch:
        return np.ascontiguousarray(frames, dtype=np.float32)
    if n_frames == 0:
        return np.zeros((0, dst_ch), dtype=np.float32)
    if src_ch == 1:
        return np.ascontiguousarray(np.repeat(frames, dst_ch, axis=1), dtype=np.float32)
    if dst_ch == 1:
        return np.ascontiguousarray(np.mean(frames, axis=1, keepdims=True, dtype=np.float32))
    if src_ch == 6 and dst_ch == 2:
        # ITU-R BS.775-3 5.1 -> stereo fold-down (normalized to prevent clipping)
        inv_sqrt2 = np.float32(0.70710678)
        scale = np.float32(1.0 / (1.0 + 0.70710678 + 0.70710678))
        left = (frames[:, 0] + inv_sqrt2 * frames[:, 2] + inv_sqrt2 * frames[:, 4]) * scale
        right = (frames[:, 1] + inv_sqrt2 * frames[:, 2] + inv_sqrt2 * frames[:, 5]) * scale
        return np.ascontiguousarray(np.stack((left, right), axis=1), dtype=np.float32)
    if src_ch > dst_ch:
        return np.ascontiguousarray(frames[:, :dst_ch], dtype=np.float32)
    out = np.zeros((n_frames, dst_ch), dtype=np.float32)
    out[:, :src_ch] = frames
    return out


def resample_audio(
    frames: np.ndarray,
    src_sr: int,
    dst_sr: int,
    quality: str = "HQ",
) -> np.ndarray:
    """Resample (num_frames, channels) float32 audio from src_sr to dst_sr using libsoxr."""
    if frames.ndim == 1:
        frames = frames[:, np.newaxis]
    ch = frames.shape[1]
    if src_sr == dst_sr or quality == "Off" or frames.shape[0] == 0:
        return np.ascontiguousarray(frames, dtype=np.float32)
    out = soxr.resample(np.ascontiguousarray(frames, dtype=np.float32), src_sr, dst_sr, quality=quality)
    if out.ndim == 1:
        out = out[:, np.newaxis]
    elif out.shape[1] != ch:
        out = out.reshape(-1, ch)
    return np.ascontiguousarray(out, dtype=np.float32)


def write_wav_formatted(
    path: str,
    samples: np.ndarray | array.array,
    sample_rate: int,
    num_channels: int,
    *,
    bit_depth: int = 24,
    sample_format: str = "pcm",
) -> WavInfo:
    """Write float32 samples to WAV in 16/24/32-bit PCM or 32-bit IEEE Float."""
    arr = np.asarray(samples, dtype=np.float32)
    if arr.ndim == 1:
        n_frames = len(arr) // num_channels
        arr = arr[: n_frames * num_channels].reshape(n_frames, num_channels)
    else:
        n_frames = arr.shape[0]
        num_channels = arr.shape[1]

    flat = np.ascontiguousarray(arr, dtype=np.float32).reshape(-1)
    if sample_format == "float":
        if bit_depth != 32:
            raise ValueError(f"Unsupported float export bit depth: {bit_depth}")
        audio_tag = WAVE_FORMAT_IEEE_FLOAT
        payload = flat.astype("<f4", copy=False).tobytes()
        bytes_per_sample = 4
    elif sample_format == "pcm":
        audio_tag = WAVE_FORMAT_PCM
        clipped = np.clip(flat, -1.0, 1.0)
        if bit_depth == 16:
            payload = np.rint(clipped * 32767.0).astype("<i2").tobytes()
            bytes_per_sample = 2
        elif bit_depth == 24:
            scaled = np.rint(clipped.astype(np.float64) * 8388607.0).astype("<i4")
            payload = scaled.view(np.uint8).reshape(-1, 4)[:, :3].tobytes()
            bytes_per_sample = 3
        elif bit_depth == 32:
            payload = np.rint(clipped.astype(np.float64) * 2147483647.0).astype("<i4").tobytes()
            bytes_per_sample = 4
        else:
            raise ValueError(f"Unsupported PCM export bit depth: {bit_depth}")
    else:
        raise ValueError(f"Unsupported sample_format: {sample_format}")

    block_align = num_channels * bytes_per_sample
    byte_rate = sample_rate * block_align
    data_size = len(payload)

    fmt_chunk = struct.pack(
        "<4sIHHIIHH",
        b"fmt ",
        16,
        audio_tag,
        num_channels,
        sample_rate,
        byte_rate,
        block_align,
        bit_depth,
    )
    fact_chunk = b""
    if audio_tag == WAVE_FORMAT_IEEE_FLOAT:
        fact_chunk = struct.pack("<4sII", b"fact", 4, n_frames)

    data_hdr = struct.pack("<4sI", b"data", data_size)
    pad = b"\x00" if (data_size & 1) else b""
    riff_size = 4 + len(fmt_chunk) + len(fact_chunk) + len(data_hdr) + data_size + len(pad)
    riff_hdr = struct.pack("<4sI4s", b"RIFF", riff_size, b"WAVE")

    data_offset = len(riff_hdr) + len(fmt_chunk) + len(fact_chunk) + len(data_hdr)
    with open(path, "wb") as f:
        f.write(riff_hdr)
        f.write(fmt_chunk)
        if fact_chunk:
            f.write(fact_chunk)
        f.write(data_hdr)
        f.write(payload)
        if pad:
            f.write(pad)

    return WavInfo(
        path=path,
        sample_rate=sample_rate,
        num_channels=num_channels,
        bit_depth=bit_depth,
        sample_format=sample_format,
        num_frames=n_frames,
        data_offset=data_offset,
        data_size=data_size,
        block_align=block_align,
    )


class StreamingWavReader:
    """Real-time chunked WAV reader with live soxr resampling and channel adaptation.

    Yields exact (block_size * target_channels) interleaved float32 blocks with near-zero
    startup latency regardless of WAV length, and supports instant reset() for looping.
    """

    def __init__(
        self,
        path: str,
        target_sr: int,
        target_channels: int,
        block_size: int,
        *,
        quality: str = "HQ",
        chunk_frames: int = 4096,
    ):
        self.info = probe_wav(path)
        self.target_sr = int(target_sr)
        self.target_channels = max(1, int(target_channels))
        self.block_size = max(1, int(block_size))
        self.quality = quality
        self._chunk_frames = max(256, int(chunk_frames))
        self._needs_resample = (
            quality != "Off" and self.info.sample_rate != self.target_sr
        )

        self._file: BinaryIO | None = open(path, "rb")  # noqa: SIM115
        self._file.seek(self.info.data_offset)
        self._bytes_remaining = self.info.data_size
        self._eof_flushed = False
        self._resampler: soxr.ResampleStream | None = (
            soxr.ResampleStream(
                self.info.sample_rate,
                self.target_sr,
                self.target_channels,
                dtype="float32",
                quality=quality,
            )
            if self._needs_resample
            else None
        )
        self._pending = np.zeros((0, self.target_channels), dtype=np.float32)

    @property
    def effective_sample_rate(self) -> int:
        return self.target_sr if self._needs_resample else self.info.sample_rate

    def reset(self) -> None:
        if self._file is not None:
            self._file.seek(self.info.data_offset)
        self._bytes_remaining = self.info.data_size
        self._eof_flushed = False
        self._pending = np.zeros((0, self.target_channels), dtype=np.float32)
        if self._resampler is not None:
            self._resampler.clear()

    def close(self) -> None:
        if self._file is not None:
            self._file.close()
            self._file = None

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *args) -> None:
        self.close()

    def read_block(self) -> bytes | None:
        """Return the next exact interleaved float32 block, or None at EOF."""
        assert self._file is not None
        while self._pending.shape[0] < self.block_size and not self._eof_flushed:
            to_read = min(self._chunk_frames * self.info.block_align, self._bytes_remaining)
            raw = self._file.read(to_read) if to_read > 0 else b""
            self._bytes_remaining -= len(raw)
            is_last = self._bytes_remaining <= 0 or len(raw) == 0

            decoded = decode_wav_bytes(raw, self.info) if raw else np.zeros((0, self.info.num_channels), dtype=np.float32)
            adapted = adapt_channels(decoded, self.target_channels)

            if self._resampler is not None:
                chunk_out = self._resampler.resample_chunk(adapted, last=is_last)
                if chunk_out.ndim == 1:
                    chunk_out = chunk_out[:, np.newaxis]
            else:
                chunk_out = adapted

            if chunk_out.shape[0] > 0:
                if self._pending.shape[0] == 0:
                    self._pending = np.ascontiguousarray(chunk_out, dtype=np.float32)
                else:
                    self._pending = np.concatenate((self._pending, chunk_out), axis=0)

            if is_last:
                self._eof_flushed = True

        n_avail = self._pending.shape[0]
        if n_avail == 0:
            return None
        if n_avail >= self.block_size:
            blk = np.ascontiguousarray(self._pending[: self.block_size], dtype=np.float32)
            self._pending = self._pending[self.block_size :]
            return blk.tobytes()

        # Final partial block at EOF — zero-pad to block_size
        blk = np.zeros((self.block_size, self.target_channels), dtype=np.float32)
        blk[:n_avail] = self._pending
        self._pending = np.zeros((0, self.target_channels), dtype=np.float32)
        return blk.tobytes()


def convert_wav_file(
    src_path: str,
    dst_path: str,
    *,
    target_sr: int,
    target_channels: int,
    bit_depth: int = 24,
    sample_format: str = "pcm",
    quality: str = "HQ",
) -> tuple[WavInfo, WavInfo]:
    """Offline resample + channel-adapt + bit-depth convert a WAV file directly."""
    frames, src_info = read_wav_any(src_path)
    adapted = adapt_channels(frames, target_channels)
    resampled = resample_audio(adapted, src_info.sample_rate, target_sr, quality=quality)
    out_sr = target_sr if quality != "Off" else src_info.sample_rate
    dst_info = write_wav_formatted(
        dst_path,
        resampled,
        out_sr,
        target_channels,
        bit_depth=bit_depth,
        sample_format=sample_format,
    )
    return src_info, dst_info
