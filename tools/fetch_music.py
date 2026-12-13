"""按收藏口味，从「可自由使用」的曲库里找歌并下载到 music/。

三条来源，都只收公共领域 / CC0 / CC BY / CC BY-SA（NC、ND 直接跳过）：
  commons  维基共享资源（默认，免 Key，国内可直连）——古典、民乐、CC 独立音乐
  archive  Internet Archive 的 netlabels / opensource_audio 馆藏（需要能连 archive.org）
  jamendo  Jamendo（需要免费申请的 client_id）

挑歌依据（按优先级）：
  --tags      直接给英文标签，如 "piano,ambient"
  --favorites 收藏里的歌名（逗号或换行分隔，也可以传文件路径），常见中文词会映射成
              英文标签；设备开机日志里的「收藏[n] 歌名」可以直接粘过来
  --like      兜底关键词
都没有就退回默认标签 piano / ambient。

用法：
  python tools/fetch_music.py --dry-run --tags piano            # 只看候选
  python tools/fetch_music.py --favorites "雨的印记,月光"        # 按口味抓 3 首
  python tools/fetch_music.py --source archive --tags jazz      # 换 Internet Archive
  python tools/fetch_music.py --jamendo-client-id xxxx --tags chillout

下完再打包进分区：
  python tools/pack_music.py
  python -m esptool --chip esp32c3 -p COM3 -b 921600 write_flash 0x210000 assets/music.bin

下载记录追加到 music/credits.txt；CC BY / BY-SA 要求署名，别删这个文件。
"""
import argparse
import html
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MUSIC_DIR = os.path.join(ROOT, "music")
CREDITS = os.path.join(MUSIC_DIR, "credits.txt")

UA = "aipassport-fetch/1.0 (personal offline music player; contact: local user)"

# 常见中文口味词 -> 英文标签（各曲库都按英文标签索引）
TASTE = {
    "钢琴": "piano", "吉他": "guitar", "古筝": "guzheng", "古琴": "guqin",
    "小提琴": "violin", "大提琴": "cello", "笛": "flute", "管乐": "wind",
    "轻音乐": "ambient", "纯音乐": "instrumental", "器乐": "instrumental",
    "电子": "electronic", "爵士": "jazz", "古典": "classical", "民谣": "folk",
    "摇滚": "rock", "嘻哈": "hiphop", "说唱": "hiphop", "流行": "pop",
    "治愈": "ambient", "安静": "ambient", "夜晚": "night", "雨": "rain",
    "海浪": "ocean", "森林": "nature", "睡眠": "sleep", "学习": "study",
    "专注": "focus", "冥想": "meditation", "咖啡": "lounge", "钢琴曲": "piano",
    "交响": "orchestra", "合唱": "choir", "巴洛克": "baroque", "浪漫": "romantic",
}

# 许可白名单 / 黑名单：先排 NC、ND，再要求命中白名单
ALLOW = ("publicdomain", "public domain", "cc0", "cc-zero", "cc by", "cc-by",
         "by-sa", "attribution", "sharealike", "/licenses/by")
DENY = ("nc", "nd", "noncommercial", "non-commercial", "noderiv", "no derivative")


def get(url, timeout=30):
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read()


def get_json(url, timeout=30):
    return json.loads(get(url, timeout).decode("utf-8", "replace"))


def license_ok(text):
    """许可判定：NC/ND 一律跳过，其余必须命中白名单。"""
    low = (text or "").lower()
    if not low:
        return False
    if "by-nc" in low or "by-nd" in low or "by-nc-" in low:
        return False
    if "/nc/" in low or "/nd/" in low:
        return False
    if "noncommercial" in low or "noderiv" in low:
        return False
    return any(k in low for k in ALLOW)


def safe_name(text, limit=70):
    text = re.sub(r'[\\/:*?"<>|\r\n\t]+', " ", text or "track").strip()
    text = re.sub(r"\s+", " ", text)
    return text[:limit] or "track"


def strip_tags(text):
    return html.unescape(re.sub(r"<[^>]+>", "", text or "")).strip()


def parse_len(value):
    """length 可能是 214、"3:34" 或 "1:02:03"。"""
    if value is None:
        return 0
    text = str(value).strip()
    if ":" not in text:
        try:
            return int(float(text))
        except ValueError:
            return 0
    sec = 0
    for part in text.split(":"):
        try:
            sec = sec * 60 + int(float(part))
        except ValueError:
            return 0
    return sec


def tags_from_text(text):
    tags = []
    for zh, en in TASTE.items():
        if zh in text:
            tags.append(en)
    for word in re.findall(r"[A-Za-z][A-Za-z\-]{2,}", text):
        tags.append(word.lower())
    out = []
    for t in tags:
        if t not in out:
            out.append(t)
    return out


def build_tags(args):
    if args.tags:
        return [t.strip().lower() for t in args.tags.split(",") if t.strip()]
    text = ""
    if args.favorites:
        if os.path.isfile(args.favorites):
            with open(args.favorites, encoding="utf-8") as f:
                text += f.read()
        else:
            text += args.favorites
    if args.like:
        text += " " + args.like
    tags = tags_from_text(text) if text.strip() else []
    return tags or ["piano", "ambient"]


# --------------------------------------------------------------------------
# 维基共享资源（默认源：免 Key，国内可直连，音频多为民乐/古典/CC 独立音乐）
# --------------------------------------------------------------------------

AUDIO_EXT = (".ogg", ".oga", ".mp3", ".flac", ".wav", ".opus", ".m4a")


def commons_candidates(tags, limit, min_sec, max_sec):
    query = "filetype:audio " + " ".join(t.replace('"', "") for t in tags)
    params = {
        "action": "query", "format": "json", "generator": "search",
        "gsrsearch": query, "gsrnamespace": "6", "gsrlimit": str(limit * 6),
        "prop": "imageinfo", "iiprop": "url|size|extmetadata|mime",
        "iiextmetadatafilter": "LicenseShortName|LicenseUrl|Artist|Duration",
    }
    url = "https://commons.wikimedia.org/w/api.php?" + urllib.parse.urlencode(params)
    pages = (get_json(url).get("query") or {}).get("pages") or {}
    out = []
    for page in pages.values():
        info = (page.get("imageinfo") or [{}])[0]
        href = info.get("url", "")
        # Commons 的 URL 尾巴带 ?utm_source=...，扩展名要按 path 判
        path = urllib.parse.urlparse(href).path
        ext = os.path.splitext(path)[1].lower()
        if ext not in AUDIO_EXT:
            continue
        size = int(info.get("size") or 0)
        if size < 300 * 1024 or size > 20 * 1024 * 1024:
            continue
        meta = info.get("extmetadata") or {}
        lic = strip_tags((meta.get("LicenseShortName") or {}).get("value", ""))
        lic_url = strip_tags((meta.get("LicenseUrl") or {}).get("value", ""))
        if not license_ok(lic + " " + lic_url):
            continue
        sec = parse_len(strip_tags((meta.get("Duration") or {}).get("value", "")))
        if sec and (sec < min_sec or sec > max_sec):
            continue
        out.append({
            "title": os.path.splitext(os.path.basename(urllib.parse.unquote(path)))[0],
            "creator": strip_tags((meta.get("Artist") or {}).get("value", "Wikimedia"))[:60],
            "license": lic or lic_url,
            "page": info.get("descriptionurl", ""),
            "audio": href,
            "ext": ext,
            "sec": sec,
            "size": size,
        })
        if len(out) >= limit * 3:
            break
    return out


# --------------------------------------------------------------------------
# Internet Archive（需要能连 archive.org）
# --------------------------------------------------------------------------

def ia_search(tags, rows):
    clauses = []
    for t in tags:
        t = t.replace('"', "")
        clauses.append(f'subject:("{t}")')
        clauses.append(f'title:("{t}")')
    expr = " OR ".join(clauses)
    query = (f"mediatype:(audio) AND ({expr}) AND "
             f"(collection:(netlabels) OR collection:(opensource_audio)) AND "
             f"licenseurl:(*publicdomain* OR *creativecommons.org*)")
    params = {"q": query, "rows": str(rows), "page": "1", "output": "json",
              "sort[]": "downloads desc"}
    url = "https://archive.org/advancedsearch.php?" + urllib.parse.urlencode(params) + \
        "&fl[]=identifier&fl[]=title&fl[]=creator&fl[]=licenseurl"
    return (get_json(url).get("response") or {}).get("docs") or []


def ia_pick_file(identifier, min_sec, max_sec):
    meta = get_json(f"https://archive.org/metadata/{urllib.parse.quote(identifier)}")
    if not license_ok(meta.get("metadata", {}).get("licenseurl", "")):
        return None
    best = None
    for f in meta.get("files", []):
        name = f.get("name", "")
        if not name.lower().endswith(".mp3") or f.get("private"):
            continue
        sec = parse_len(f.get("length"))
        if sec < min_sec or sec > max_sec:
            continue
        size = int(f.get("size") or 0)
        if size and (size < 300 * 1024 or size > 20 * 1024 * 1024):
            continue
        score = 0 if f.get("format") == "VBR MP3" else 1
        if best is None or score < best[0]:
            best = (score, name, sec, size)
    if not best:
        return None
    _, name, sec, size = best
    return {
        "title": meta.get("metadata", {}).get("title") or identifier,
        "creator": str(meta.get("metadata", {}).get("creator") or "unknown")[:60],
        "license": meta.get("metadata", {}).get("licenseurl", ""),
        "page": f"https://archive.org/details/{identifier}",
        "audio": f"https://archive.org/download/{urllib.parse.quote(identifier)}/"
                 f"{urllib.parse.quote(name)}",
        "ext": ".mp3", "sec": sec, "size": size,
    }


def ia_candidates(tags, rows, min_sec, max_sec):
    out = []
    for doc in ia_search(tags, rows):
        if not license_ok(doc.get("licenseurl", "")):
            continue
        try:
            hit = ia_pick_file(doc["identifier"], min_sec, max_sec)
        except (urllib.error.URLError, TimeoutError, ValueError) as e:
            print(f"  [跳过] {doc.get('identifier')}: {e}")
            continue
        if hit:
            out.append(hit)
        time.sleep(0.2)
    return out


# --------------------------------------------------------------------------
# Jamendo（可选，需要 client_id）
# --------------------------------------------------------------------------

def jamendo_candidates(client_id, tags, limit, min_sec, max_sec):
    params = {"client_id": client_id, "format": "json", "limit": str(limit),
              "fuzzytags": "+".join(tags), "audioformat": "mp32",
              "include": "licenses"}
    url = "https://api.jamendo.com/v3.0/tracks/?" + urllib.parse.urlencode(params)
    out = []
    for tr in get_json(url).get("results", []):
        if not license_ok(tr.get("license_ccurl", "")):
            continue
        sec = int(tr.get("duration") or 0)
        if sec < min_sec or sec > max_sec:
            continue
        out.append({
            "title": tr.get("name") or "track",
            "creator": (tr.get("artist_name") or "unknown")[:60],
            "license": tr.get("license_ccurl", ""),
            "page": tr.get("shareurl", ""),
            "audio": tr.get("audio"), "ext": ".mp3", "sec": sec, "size": 0,
        })
    return out


# --------------------------------------------------------------------------

def download(hit, taken):
    base = safe_name(hit["title"])
    name = base + hit["ext"]
    n = 2
    while name.lower() in taken or os.path.exists(os.path.join(MUSIC_DIR, name)):
        name = f"{base} ({n}){hit['ext']}"
        n += 1
    os.makedirs(MUSIC_DIR, exist_ok=True)
    data = get(hit["audio"], timeout=180)
    if len(data) < 100 * 1024:
        raise ValueError(f"下载内容太小（{len(data)} 字节），可能不是音频")
    with open(os.path.join(MUSIC_DIR, name), "wb") as f:
        f.write(data)
    taken.add(name.lower())
    with open(CREDITS, "a", encoding="utf-8") as f:
        f.write(f"{name} | {hit['creator']} | {hit['license']} | {hit['page']}\n")
    return name, len(data)


def main():
    ap = argparse.ArgumentParser(description="按口味抓免费授权的歌到 music/")
    ap.add_argument("--favorites", help="收藏歌名（逗号/换行分隔），或包含这些歌名的文件")
    ap.add_argument("--tags", help="英文标签，逗号分隔，优先于 --favorites")
    ap.add_argument("--like", help="兜底关键词")
    ap.add_argument("--limit", type=int, default=3, help="最多下载几首（默认 3）")
    ap.add_argument("--min-sec", type=int, default=90, help="最短时长秒（默认 90）")
    ap.add_argument("--max-sec", type=int, default=480, help="最长时长秒（默认 480）")
    ap.add_argument("--source", choices=["commons", "archive", "jamendo"],
                    default="commons", help="来源，默认 commons（国内可直连）")
    ap.add_argument("--jamendo-client-id", help="Jamendo client_id，给了就直接走 Jamendo")
    ap.add_argument("--dry-run", action="store_true", help="只列候选，不下载")
    args = ap.parse_args()

    tags = build_tags(args)
    print(f"口味标签：{', '.join(tags)}")

    try:
        if args.jamendo_client_id:
            hits = jamendo_candidates(args.jamendo_client_id, tags, args.limit,
                                      args.min_sec, args.max_sec)
        elif args.source == "archive":
            hits = ia_candidates(tags, args.limit * 6, args.min_sec, args.max_sec)
        elif args.source == "jamendo":
            raise SystemExit("Jamendo 需要 --jamendo-client-id（devportal.jamendo.com 免费申请）")
        else:
            hits = commons_candidates(tags, args.limit, args.min_sec, args.max_sec)
    except (urllib.error.URLError, TimeoutError) as e:
        raise SystemExit(f"网络请求失败：{e}（commons 源不通就试 --source archive 或挂代理）")

    seen = set()
    picked = []
    for hit in hits:
        key = (hit["title"] or "").strip().lower()
        if not key or key in seen:
            continue
        seen.add(key)
        picked.append(hit)
        if len(picked) >= args.limit:
            break

    if not picked:
        print("没找到符合条件的歌：换个标签，或放宽 --min-sec / --max-sec")
        return 1

    taken = set()
    saved = []
    for hit in picked:
        print(f"  [{'候选' if args.dry_run else '下载'}] {hit['title'][:44]} — "
              f"{hit['creator'][:28]} ({hit['sec'] or '?'}s) {hit['license']}")
        if args.dry_run:
            continue
        try:
            name, size = download(hit, taken)
            saved.append(name)
            print(f"         -> music/{name} ({size / 1024:.0f}KB)")
        except (urllib.error.URLError, TimeoutError, ValueError) as e:
            print(f"         [失败] {e}")

    if args.dry_run:
        print("\n--dry-run：没有下载，去掉它才会真正存到 music/")
        return 0
    if not saved:
        print("一首都没下成，检查网络或换来源")
        return 1
    print(f"\n完成 {len(saved)} 首，署名追加到 music/credits.txt")
    print("下一步：python tools/pack_music.py，然后烧 0x210000")
    return 0


if __name__ == "__main__":
    sys.exit(main())
