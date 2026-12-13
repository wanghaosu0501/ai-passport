"""把音频打包成 assets/music.bin（Opus 28kbps / 48kHz 单声道 / 20ms 帧）。

容器格式（小端，与 components/player/include/music_assets.h 一一对应）：
  header: "AIP1" | version:u16 | count:u16 | sample_rate:u16
          | frame_bytes:u16 | frame_ms:u16 | codec:u16         = 16 字节
  track : name[64] | offset:u32 | frames:u32                   = 72 字节 x count
  payload: 各曲音频帧首尾相接（无分隔，帧长固定 = frame_bytes）
  codec : 0 = LC3, 1 = Opus（固件按这个字段选解码器）

用法：
  python tools/pack_music.py                  # 打包 music/ 下的音频
  python tools/pack_music.py a.mp3 b.flac     # 指定文件
  python tools/pack_music.py --demo           # 没素材时生成三首测试音
  python tools/pack_music.py --bitrate 48000  # 提码率，容量相应变少

依赖：numpy soundfile（重采样用 scipy，读标题用 mutagen，都可选）；
      Opus 编码需要 libopus —— pip install pyogg 自带 opus.dll。

烧录（分区表见 partitions.csv，assets 在 0x210000）：
  python -m esptool --chip esp32c3 -p COM3 -b 921600 write_flash 0x210000 assets/music.bin
"""
import argparse
import glob
import os
import struct
import sys
import tempfile
import unicodedata

import numpy as np
import soundfile as sf

try:  # 高质量重采样
    from scipy.signal import resample_poly
except ImportError:
    resample_poly = None

try:  # 读 ID3 标题；没装就退回文件名
    from mutagen import File as MutagenFile
except ImportError:
    MutagenFile = None

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_OUT = os.path.join(ROOT, "assets", "music.bin")
SRC_DIRS = [os.path.join(ROOT, "music"), os.path.join(ROOT, "assets", "music")]
EXTS = ("*.mp3", "*.wav", "*.flac", "*.ogg", "*.m4a")

MAGIC = b"AIP1"
VERSION = 1
NAME_LEN = 64
HEADER_FMT = "<4sHHHHHH"
TRACK_FMT = f"<{NAME_LEN}sII"
HEADER_SIZE = struct.calcsize(HEADER_FMT)   # 16
TRACK_SIZE = struct.calcsize(TRACK_FMT)     # 72

# Opus 只支持 48kHz 原生采样，帧 20ms；码率决定每帧字节数（CBR）。
SAMPLE_RATE = 48000
FRAME_MS = 20
DEFAULT_BITRATE = 28000

# 出厂/内置字库只有简体字形，日文异体字先归一，避免显示成方块
VARIANT_MAP = {"桜": "樱", "髙": "高", "﨑": "崎", "蛍": "萤", "歩": "步"}


def resample(x, sr_in, sr_out):
    """重采样：优先 scipy 多相滤波（抗混叠 + 插值一步到位）。"""
    if sr_in == sr_out:
        return x
    if resample_poly is not None:
        from math import gcd
        g = gcd(sr_out, sr_in)
        return resample_poly(x, sr_out // g, sr_in // g)
    if sr_in > sr_out:
        n = 63
        fc = 0.45 * sr_out / sr_in
        i = np.arange(n) - (n - 1) / 2
        h = np.sinc(2 * fc * i) * np.hamming(n)
        x = np.convolve(x, h / h.sum(), mode="same")
    t = np.arange(int(len(x) * sr_out / sr_in)) / sr_out
    return np.interp(t, np.arange(len(x)) / sr_in, x)


def load_audio(path, sr_out):
    """任意格式（libsndfile 支持的）→ sr_out 单声道 float64。"""
    x, sr = sf.read(path, dtype="float64", always_2d=True)
    x = x.mean(axis=1) if x.shape[1] > 1 else x[:, 0]
    return resample(x, sr, sr_out)


def normalize(x):
    """逐曲归一化到 0.9 峰值：直接 clip 会在素材偏响时硬削波。"""
    peak = float(np.max(np.abs(x))) if x.size else 0.0
    if peak > 0:
        x = x * (0.9 / peak) if peak > 0.9 else x * min(0.9 / peak, 2.0)
    return x


def _opus_lib():
    """libopus：用 pyogg 自带的 opus.dll，省去自己编。"""
    import ctypes
    try:
        import pyogg
    except ImportError:
        raise SystemExit("Opus 编码需要 libopus：pip install pyogg（wheel 自带 opus.dll）")
    path = os.path.join(os.path.dirname(pyogg.__file__), "opus.dll")
    if not os.path.isfile(path):
        raise SystemExit(f"找不到 {path}，重装 pyogg")
    lib = ctypes.CDLL(path)
    lib.opus_encoder_create.restype = ctypes.c_void_p
    lib.opus_encoder_create.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                        ctypes.POINTER(ctypes.c_int)]
    lib.opus_encoder_ctl.restype = ctypes.c_int
    lib.opus_encoder_ctl.argtypes = [ctypes.c_void_p]
    lib.opus_encode_float.restype = ctypes.c_int
    lib.opus_encode_float.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_float),
                                      ctypes.c_int, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int]
    lib.opus_encoder_destroy.restype = None
    lib.opus_encoder_destroy.argtypes = [ctypes.c_void_p]
    return lib, ctypes


def encode_opus(x, bitrate, sr, frame_ms):
    """libopus CBR：容器要求所有帧等长，所以强制 VBR=off。"""
    lib, ctypes = _opus_lib()
    err = ctypes.c_int(0)
    st = lib.opus_encoder_create(sr, 1, 2049, ctypes.byref(err))  # 2049 = OPUS_APPLICATION_AUDIO
    if not st or err.value != 0:
        raise SystemExit(f"opus 编码器创建失败: {err.value}")
    for req, val in ((4002, bitrate), (4006, 0), (4020, 1)):      # 码率 / 关 VBR / 音乐
        lib.opus_encoder_ctl(st, req, val)

    frame = sr * frame_ms // 1000
    pcm = np.ascontiguousarray(np.clip(x, -1.0, 1.0), dtype=np.float32)
    pad = (-len(pcm)) % frame
    if pad:
        pcm = np.concatenate([pcm, np.zeros(pad, np.float32)])

    maxb = 2048
    out = (ctypes.c_ubyte * maxb)()
    frames = []
    for i in range(0, len(pcm), frame):
        n = lib.opus_encode_float(
            st, pcm[i:i + frame].ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            frame, out, maxb)
        if n < 0:
            raise SystemExit(f"opus_encode 失败: {n}")
        frames.append(bytes(out[:n]))
    lib.opus_encoder_destroy(st)
    return b"".join(frames), len(frames)


def track_name(path):
    """优先用 ID3 标题，没有就退回文件名；截到 63 字节且不切碎 UTF-8。"""
    title = None
    if MutagenFile is not None:
        try:
            tags = MutagenFile(path, easy=True)
            if tags and tags.get("title"):
                title = str(tags["title"][0])
        except Exception:
            title = None
    if not title:
        title = os.path.splitext(os.path.basename(path))[0]
    for jp, cn in VARIANT_MAP.items():
        title = title.replace(jp, cn)
    title = unicodedata.normalize("NFKC", title)
    return title.encode("utf-8")[:NAME_LEN - 1].decode("utf-8", "ignore").encode("utf-8")


def demo_tracks(sr):
    """没有素材时用的三首测试音：和弦 / 扫频 / 节拍。"""
    out = []
    for name, dur, fn in (
        ("测试-和弦".encode(), 3.0,
         lambda t: sum(0.15 * np.sin(2 * np.pi * f * t) for f in (261.6, 329.6, 392.0, 523.3))),
        ("测试-扫频".encode(), 3.0,
         lambda t: 0.6 * np.sin(2 * np.pi * (200 + 3500 * t / 3.0) * t)),
        ("测试-节拍".encode(), 4.0,
         lambda t: 0.7 * np.sin(2 * np.pi * 1000 * t) * (np.mod(t, 0.5) < 0.06)),
    ):
        t = np.arange(int(sr * dur)) / sr
        out.append((name, np.clip(fn(t), -1.0, 1.0)))
    return out


def main():
    ap = argparse.ArgumentParser(description="音频 -> assets/music.bin")
    ap.add_argument("inputs", nargs="*", help="音频文件；省略则取 music/ 或 assets/music/")
    ap.add_argument("-o", "--out", default=DEFAULT_OUT)
    ap.add_argument("--bitrate", type=int, default=DEFAULT_BITRATE,
                    help="Opus 码率，默认 28000（约 30 分钟 / 6MB）")
    ap.add_argument("--demo", action="store_true", help="生成测试音（忽略 inputs）")
    args = ap.parse_args()

    frame_bytes = args.bitrate * FRAME_MS // 8000
    if frame_bytes <= 0:
        raise SystemExit(f"码率 {args.bitrate} 算出的帧长非法：{frame_bytes} B")

    if args.demo:
        items = demo_tracks(SAMPLE_RATE)
    else:
        paths = args.inputs
        if not paths:
            for d in SRC_DIRS:
                for e in EXTS:
                    paths += sorted(glob.glob(os.path.join(d, e)))
        if not paths:
            raise SystemExit(f"没有输入：{' / '.join(SRC_DIRS)} 下没有音频，或者加 --demo")
        items = [(track_name(p), load_audio(p, SAMPLE_RATE)) for p in paths]

    payload = bytearray()
    table = []
    offset = HEADER_SIZE + TRACK_SIZE * len(items)
    for name, x in items:
        data, frames = encode_opus(normalize(x), args.bitrate, SAMPLE_RATE, FRAME_MS)
        table.append((name, offset, frames))
        payload += data
        offset += len(data)
        print(f"  {name.decode('utf-8', 'replace')}: {frames * FRAME_MS / 1000:.1f}s "
              f"{len(data) / 1024:.0f}KB")

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(struct.pack(HEADER_FMT, MAGIC, VERSION, len(items), SAMPLE_RATE,
                            frame_bytes, FRAME_MS, 1))
        for name, off, frames in table:
            f.write(struct.pack(TRACK_FMT, name, off, frames))
        f.write(payload)

    total = HEADER_SIZE + TRACK_SIZE * len(items) + len(payload)
    print(f"输出 {args.out}: {len(items)} 首 / {total / 1024:.0f}KB / "
          f"{sum(t[2] for t in table) * FRAME_MS / 1000 / 60:.1f} 分钟")
    partition = 0x5F0000
    if total > partition:
        print(f"[错误] 超过 assets 分区 {partition / 1024 / 1024:.2f}MB，请减歌或降码率",
              file=sys.stderr)
        return 1
    print(f"烧录：python -m esptool --chip esp32c3 -p COM3 -b 921600 "
          f"write_flash 0x210000 {os.path.relpath(args.out, ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
