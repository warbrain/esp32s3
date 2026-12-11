"""Plot locally saved Voice diagnostic WAVs. Requires NumPy, SciPy, and Pillow."""

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import warnings

import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy.io import wavfile
from scipy.signal import spectrogram


SPEECH_BAND_HZ = (250, 8000)
PSD_RANGE_DB = (-120, -30)
WAVE_FILES = (
    ("uplink", "Decoded uplink", 48000, 2),
    ("input", "Speech gate input", 16000, 1),
    ("asr", "Final ASR input", 16000, 1),
)
PALETTE_STOPS = (
    (68, 1, 84), (65, 68, 135), (42, 120, 142),
    (34, 168, 132), (122, 209, 81), (253, 231, 37),
)


@dataclass
class Spectrum:
    label: str
    rate: int
    duration: float
    frequencies: np.ndarray
    times: np.ndarray
    density: np.ndarray
    energy: dict


def read_wav(path, expected_rate, expected_channels):
    with warnings.catch_warnings(record=True) as caught:
        rate, samples = wavfile.read(path)
    if caught:
        raise ValueError(f"{path.name}: malformed or unsupported WAV chunks")
    if samples.ndim == 1:
        samples = samples[:, np.newaxis]
    if rate != expected_rate or samples.ndim != 2 or samples.shape[1] != expected_channels:
        raise ValueError(f"{path.name}: expected {expected_rate} Hz and {expected_channels} channel(s)")
    if not samples.size:
        raise ValueError(f"{path.name}: audio data is empty")
    if samples.dtype.kind == "i" and samples.dtype.itemsize == 2:
        at_full_scale = (samples == -32768) | (samples == 32767)
        return samples.astype(np.float64) / 32768.0, at_full_scale, "pcm16"
    if samples.dtype.kind != "f" or samples.dtype.itemsize not in (4, 8):
        raise ValueError(f"{path.name}: expected signed PCM16 or IEEE float WAV samples")
    if not np.isfinite(samples).all():
        raise ValueError(f"{path.name}: nonfinite waveform samples")
    return samples.astype(np.float64), np.abs(samples) >= 1.0, f"float{samples.dtype.itemsize * 8}"


def decibels(value, power=False):
    if value <= 0:
        return None
    return float((10 if power else 20) * np.log10(value))


def signal_levels(samples, full_scale):
    peak = float(np.max(np.abs(samples)))
    # Scale before squaring to avoid overflows from malformed float levels.
    rms = peak * float(np.sqrt(np.mean((samples / peak) ** 2))) if peak else 0.0
    return {
        "rms": rms,
        "rms_dbfs": decibels(rms),
        "peak": peak,
        "peak_dbfs": decibels(peak),
        "full_scale_sample_count": int(np.count_nonzero(full_scale)),
    }


def analyze_channel(samples, full_scale, rate, label):
    window_frames = min(rate * 32 // 1000, len(samples))
    fft_frames = 1 << (window_frames - 1).bit_length()
    frequencies, times, density = spectrogram(
        samples, fs=rate, window="hann", nperseg=window_frames, noverlap=window_frames * 3 // 4,
        nfft=fft_frames, detrend=False, scaling="density", mode="psd",
    )
    if not np.isfinite(density).all():
        raise ValueError(f"{label}: sample levels exceed supported spectral range")
    low, high = SPEECH_BAND_HZ
    mean_power_per_bin = np.mean(density, axis=1) * (rate / fft_frames)
    total_power = float(np.sum(mean_power_per_bin))
    bands = {}
    for name, bins in (
        ("below_250_hz", frequencies < low),
        ("250_to_8000_hz", (frequencies >= low) & (frequencies <= high)),
        ("above_8000_hz", frequencies > high),
    ):
        if name == "above_8000_hz" and rate <= 2 * high:
            bands[name] = None
            continue
        band_power = float(np.sum(mean_power_per_bin[bins]))
        bands[name] = {
            "power": band_power,
            "power_dbfs": decibels(band_power, power=True),
            "fraction": band_power / total_power if total_power else None,
        }
    level = signal_levels(samples, full_scale)
    level["band_power"] = bands
    chunk_frames = rate // 4
    level["windows_250_ms"] = [
        {"start_seconds": start / rate, "frame_count": min(chunk_frames, len(samples) - start),
         **signal_levels(samples[start:start + chunk_frames], full_scale[start:start + chunk_frames])}
        for start in range(0, len(samples), chunk_frames)
    ]
    return Spectrum(label, rate, len(samples) / rate, frequencies, times, density, level)


def palette():
    position = np.linspace(0, 255, len(PALETTE_STOPS))
    stops = np.asarray(PALETTE_STOPS)
    return np.stack([np.interp(np.arange(256), position, stops[:, axis]) for axis in range(3)], axis=1).astype(np.uint8)


def spectral_panel(canvas, spectrum, box, min_hz, max_hz, total_seconds, colors):
    x, y, width, height = box
    first_center, last_center = float(spectrum.times[0]), float(spectrum.times[-1])
    if len(spectrum.times) > 1:
        half_hop = float(spectrum.times[1] - spectrum.times[0]) / 2
        first = max(0.0, first_center - half_hop)
        last = min(spectrum.duration, last_center + half_hop)
    else:
        first, last = 0.0, spectrum.duration
    start = round(width * first / total_seconds)
    end = max(start + 1, round(width * last / total_seconds))
    frequency_axis = np.linspace(max_hz, min_hz, height)
    density = np.stack([
        np.interp(frequency_axis, spectrum.frequencies, column)
        for column in spectrum.density.T
    ], axis=1)
    minimum_db, maximum_db = PSD_RANGE_DB
    decibel_psd = 10.0 * np.log10(np.maximum(density, 10.0 ** (minimum_db / 10)))
    indexed = np.clip((decibel_psd - minimum_db) * (255 / (maximum_db - minimum_db)), 0, 255).astype(np.uint8)
    panel = Image.fromarray(colors[indexed])
    canvas.paste(panel.resize((end - start, height), Image.Resampling.BILINEAR), (x + start, y))


def plot_spectra(spectra, output):
    width = 1450
    header_height = 112
    row_height = 238
    panel_height = 156
    footer_height = 100
    left_x, right_x, left_width, right_width = 80, 930, 780, 450
    background = "#f8fafc"
    primary = "#172034"
    secondary = "#44546a"
    canvas = Image.new("RGB", (width, header_height + row_height * len(spectra) + footer_height), background)
    draw = ImageDraw.Draw(canvas)
    title = ImageFont.load_default(size=30)
    body = ImageFont.load_default(size=20)
    small = ImageFont.load_default(size=15)
    colors = palette()
    total_seconds = max(spectrum.duration for spectrum in spectra)
    draw.text((32, 22), "Voice diagnostic audio spectra", fill=primary, font=title)
    draw.text((32, 64), "Time is relative to each saved WAV. A shorter final ASR file may omit audio retained in earlier stages.",
              fill=secondary, font=small)
    draw.text((left_x, 94), "0-8 kHz  |  Band available at every stage", fill=primary, font=small)
    draw.text((right_x, 94), "8-24 kHz  |  Available from the 48 kHz uplink only", fill=primary, font=small)
    bands = (
        (left_x, left_width, 0, 8000, 2000),
        (right_x, right_width, 8000, 24000, 4000),
    )

    for row, spectrum in enumerate(spectra):
        title_y = header_height + row * row_height + 8
        plot_y = title_y + 34
        rms, peak = spectrum.energy["rms_dbfs"], spectrum.energy["peak_dbfs"]
        rms_label = f"{rms:.1f}" if rms is not None else "silence"
        peak_label = f"{peak:.1f}" if peak is not None else "silence"
        draw.text((left_x, title_y), f"{spectrum.label}  ·  {spectrum.rate // 1000} kHz",
                  fill=primary, font=body)
        draw.text((right_x, title_y + 3), f"RMS {rms_label}  |  Peak {peak_label} dBFS",
                  fill=secondary, font=small)
        for x, w, low, high, step in bands:
            draw.rectangle((x, plot_y, x + w, plot_y + panel_height), fill="#e6ebf1", outline="#77879a")
            if spectrum.rate < 2 * high:
                draw.text((x + w // 2, plot_y + panel_height // 2), "Above Nyquist limit",
                          anchor="mm", fill=secondary, font=small)
                continue
            spectral_panel(canvas, spectrum, (x, plot_y, w, panel_height), low, high, total_seconds, colors)
            for hz in range(low, high + 1, step):
                py = plot_y + round(panel_height * (high - hz) / (high - low))
                draw.line((x - 6, py, x, py), fill=secondary)
                draw.text((x - 10, py), str(hz // 1000), anchor="rm", fill=secondary, font=small)
            for tick in range(5):
                px = x + round(w * tick / 4)
                py = plot_y + panel_height
                draw.line((px, py, px, py + 6), fill=secondary)
                time_label = f"{total_seconds * tick / 4:.2f}".rstrip("0").rstrip(".")
                draw.text((px, py + 8), time_label, anchor="mt", fill=secondary, font=small)

    footer_y = header_height + len(spectra) * row_height
    draw.text((left_x, footer_y), "Horizontal axis: seconds  |  Vertical axis: kHz", fill=secondary, font=small)
    gradient = Image.fromarray(np.tile(colors[np.newaxis, :, :], (14, 1, 1)))
    canvas.paste(gradient, (left_x, footer_y + 28))
    draw.text((left_x, footer_y + 47), str(PSD_RANGE_DB[0]), fill=secondary, font=small)
    draw.text((left_x + 255, footer_y + 47), str(PSD_RANGE_DB[1]), anchor="ra", fill=secondary, font=small)
    draw.text((left_x + 273, footer_y + 26), "Power spectral density (dBFS/Hz)", fill=secondary, font=small)
    canvas.save(output)


def inspect(prefix, output_dir):
    spectra = []
    report = {
        "time_origin": "start_of_each_saved_wav",
        "full_scale_counts": "PCM16 rails, or absolute IEEE float sample >= 1",
        "spectral_estimator": "mean of Hann-window PSD frames; up to 32 ms and 75% overlap",
        "stages": {},
    }
    for stage, label, rate, channel_count in WAVE_FILES:
        source = prefix.with_name(f"{prefix.name}-{stage}.wav")
        if not source.is_file():
            continue
        samples, full_scale, encoding = read_wav(source, rate, channel_count)
        channels = ("left", "right") if channel_count == 2 else ("mono",)
        analyzed = {}
        for index, channel in enumerate(channels):
            channel_label = f"{label} {channel}" if channel_count == 2 else label
            spectrum = analyze_channel(samples[:, index], full_scale[:, index], rate, channel_label)
            spectra.append(spectrum)
            analyzed[channel] = spectrum.energy
        report["stages"][stage] = {
            "sample_rate_hz": rate,
            "encoding": encoding,
            "frame_count": len(samples),
            "sample_count": samples.size,
            "duration_seconds": len(samples) / rate,
            "channels": analyzed,
        }
    if not spectra:
        raise ValueError("No diagnostic WAVs found for the request prefix")
    output_dir.mkdir(parents=True, exist_ok=True)
    image_file = output_dir / f"{prefix.name}-spectrum.png"
    report_file = output_dir / f"{prefix.name}-metrics.json"
    plot_spectra(spectra, image_file)
    report_file.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    return image_file, report_file


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="Example: python voice/tools/inspect_audio_samples.py path/to/42",
    )
    parser.add_argument("request_prefix", type=Path,
                        help="path without -uplink.wav, -input.wav, or -asr.wav")
    parser.add_argument("--output-dir", type=Path, help="write results here instead of next to the WAVs")
    options = parser.parse_args()
    try:
        for output in inspect(options.request_prefix, options.output_dir or options.request_prefix.parent):
            print(output)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
