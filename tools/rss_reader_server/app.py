import email.utils
import hmac
import http.client
import html
import io
import json
import logging
import os
import re
import sqlite3
import struct
import threading
import time
import zlib
from pathlib import Path
from tempfile import NamedTemporaryFile
from urllib.parse import urlsplit

from flask import Flask, Response, abort, jsonify, request, send_file
from PIL import Image, ImageOps
from waitress import serve
from werkzeug.exceptions import HTTPException

from feeds import configured_sources, database, digest, fetch, image_size_attributes, initialize, refresh_source, web_url

LOG = logging.getLogger(__name__)
KEY = re.compile(r"[0-9a-f]{32}\Z")
TOKEN = re.compile(r"[0-9a-f]{64}\Z")
IMAGE_LIMIT = 12 * 1024 * 1024
IMAGE_CACHE_BYTES = 128 * 1024 * 1024
RSS_RESPONSE_LIMIT = 240 * 1024
IMAGE_EDGE = 1400
IMAGE_HEADER_BYTES = 128 * 1024
IMAGE_SIZE_RETRIES = 3600
Image.MAX_IMAGE_PIXELS = 20_000_000


def config_from(path):
    config = json.loads(path.read_text(encoding="utf-8"))
    for collection in (config["categories"], config["sources"]):
        ids = [item["id"] for item in collection]
        if (len(set(ids)) != len(ids)
                or not all(re.fullmatch(r"[a-z][a-z0-9_-]{0,39}", value) and value != "all" for value in ids)):
            raise ValueError("invalid or duplicate category/source ID")
    known = {item["id"] for item in config["categories"]}
    if any(source["category"] not in known for source in config["sources"]):
        raise ValueError("source category does not exist")
    return config


def number(name, default, low, high):
    value = request.args.get(name, str(default))
    if not value.isascii() or not value.isdecimal() or len(value) > 5:
        abort(400, description=f"invalid {name}")
    result = int(value)
    if not low <= result <= high:
        abort(400, description=f"invalid {name}")
    return result


def image_mode():
    mode = request.args.get("images", "nas")
    if mode not in ("nas", "source"):
        abort(400, description="images must be nas or source")
    return mode


def image_info(image, mode):
    ident = image["id"]
    jpeg = f"/v1/media/{ident}.jpg"
    gray4 = f"/v1/media/{ident}.gray4"
    return {"id": ident, "cdn_url": image["url"], "jpeg": jpeg, "gray4": gray4,
            "url": gray4 if mode == "nas" else image["url"]}


def media_sizes(conn, rows):
    ids = {image["id"] for row in rows for image in json.loads(row["images"])}
    if not ids:
        return {}
    args = ",".join("?" for _ in ids)
    return {row["id"]: (row["width"], row["height"]) for row in conn.execute(
        f"SELECT id, width, height FROM media_dimensions WHERE width>0 AND id IN ({args})", tuple(ids))}


def image_markup(content, image, dest, sizes):
    origin = f'<img src="{html.escape(image["url"], quote=True)}"'
    replacement = f'<img src="{html.escape(dest, quote=True)}"'
    size = sizes.get(image["id"])
    if not size:
        return content.replace(origin, replacement, 1)
    attributes = image_size_attributes(*size)
    return re.sub(re.escape(origin) + r'(?: width="[0-9]+" height="[0-9]+")?',
                  lambda _: replacement + attributes, content, count=1)


def item_object(row, mode, detail=False, sizes=None):
    images = json.loads(row["images"])
    result = {"id": row["id"], "title": row["title"], "source": row["source"],
              "category": row["category"], "published_at": row["timestamp"],
              "link": row["url"], "cover_media": image_info(images[0], mode) if images else None}
    if detail:
        media = [image_info(image, mode) for image in images]
        content = row["content_html"]
        sizes = sizes or {}
        for image, item in zip(images, media):
            dest = item["jpeg"] if mode == "nas" else item["cdn_url"]
            content = image_markup(content, image, dest, sizes)
            if image["id"] in sizes:
                item["width"], item["height"] = sizes[image["id"]]
        result.update({"body": row["body"], "body_html": content, "image_media": media})
    return result


def filtered_query(source, category, cursor, newest):
    clauses, args = [], []
    if source:
        clauses.append("source=?")
        args.append(source)
    if category:
        clauses.append("category=?")
        args.append(category)
    operator = "<" if newest else ">"
    direction = "DESC" if newest else "ASC"
    if cursor:
        when, ident = cursor
        clauses.append(f"(timestamp,id) {operator} (?,?)")
        args.extend((when, ident))
    where = " WHERE " + " AND ".join(clauses) if clauses else ""
    return f"SELECT * FROM articles{where} ORDER BY timestamp {direction}, id {direction} LIMIT ?", args


def parse_cursor(value):
    if not value:
        return None
    match = re.fullmatch(r"(-?[0-9]{1,13})\.([0-9a-f]{32})", value)
    if not match:
        abort(400, description="invalid cursor")
    return int(match[1]), match[2]


def gray4_bytes(image):
    # Same G4Z1 wire format as the XHS reader. White pad on odd row widths.
    width, height = image.size
    pixels = image.convert("L").tobytes()
    output = bytearray()
    for start in range(0, len(pixels), width):
        row = pixels[start:start + width]
        if width % 2:
            row += b"\xff"
        output.extend((left & 0xf0) | (right >> 4) for left, right in zip(row[::2], row[1::2]))
    return struct.pack(">4sHH", b"G4Z1", width, height) + zlib.compress(output, level=6)


def oriented_size(source, header_only=False):
    if source.width * source.height > Image.MAX_IMAGE_PIXELS:
        raise ValueError("image exceeds pixel limit")
    # PNG may attempt to decode the full image when asking for EXIF that is
    # absent from its headers.
    if header_only and source.format != "JPEG" and "exif" not in source.info:
        return source.size
    return ((source.height, source.width) if source.getexif().get(274) in (5, 6, 7, 8)
            else source.size)


def image_header_size(data):
    if data[:4] == b"RIFF" and data[8:12] == b"WEBP" and len(data) >= 30:
        # libwebp's Pillow adapter wants the entire container. For a range
        # response, the canvas is already available in the first WebP chunk.
        chunk = data[12:16]
        if chunk == b"VP8X" and not (data[20] & 0x08):
            width = 1 + int.from_bytes(data[24:27], "little")
            height = 1 + int.from_bytes(data[27:30], "little")
        elif chunk == b"VP8L" and data[20] == 0x2f:
            bits = int.from_bytes(data[21:25], "little")
            width, height = 1 + (bits & 0x3fff), 1 + ((bits >> 14) & 0x3fff)
        elif chunk == b"VP8 " and data[23:26] == bytes((0x9d, 0x01, 0x2a)):
            width, height = (value & 0x3fff for value in struct.unpack_from("<HH", data, 26))
        else:
            # An EXIF chunk may be past the received prefix. Use the complete
            # image decoder when the image is small enough to be present.
            width = height = 0
        if width and height:
            if width * height > Image.MAX_IMAGE_PIXELS:
                raise ValueError("image exceeds pixel limit")
            return width, height
    with Image.open(io.BytesIO(data)) as image:
        return oriented_size(image, header_only=True)


def remember_media_size(path, ident, size):
    with database(path) as conn:
        conn.execute("""INSERT INTO media_dimensions VALUES (?,?,?,?)
                        ON CONFLICT(id) DO UPDATE SET width=excluded.width, height=excluded.height,
                        checked_at=excluded.checked_at
                        WHERE excluded.width>0 OR media_dimensions.width=0""",
                     (ident, *size, int(time.time())))


def probe_media_sizes(path):
    cutoff = int(time.time()) - IMAGE_SIZE_RETRIES
    with database(path) as conn:
        pending = conn.execute(
            """SELECT media.id, media.url, media.referer FROM articles
               JOIN json_each(articles.images) AS image
               JOIN media ON media.id=json_extract(image.value,'$.id')
               LEFT JOIN media_dimensions ON media_dimensions.id=media.id
               WHERE media_dimensions.id IS NULL OR
                     (media_dimensions.width=0 AND media_dimensions.checked_at<=?)
               ORDER BY articles.timestamp DESC, articles.id DESC, CAST(image.key AS INTEGER)
               LIMIT 8""", (cutoff,)).fetchall()
    for record in pending:
        size = (0, 0)
        try:
            _, _, data, _ = fetch(record["url"], IMAGE_HEADER_BYTES,
                                  {"Accept": "image/*", "Referer": record["referer"]}, prefix=True)
            size = image_header_size(data)
        except (OSError, ValueError, SyntaxError, struct.error,
                Image.DecompressionBombError, http.client.HTTPException):
            pass
        remember_media_size(path, record["id"], size)
    return len(pending)


def image_size_loop(path):
    while True:
        try:
            count = probe_media_sizes(path)
        except sqlite3.Error:
            LOG.exception("database error while probing image dimensions")
            count = 0
        time.sleep(2 if count else 10)


class Media:
    def __init__(self, directory, database_path):
        self.directory = directory
        self.database_path = database_path
        directory.mkdir(parents=True, exist_ok=True)
        self.download_slots = threading.BoundedSemaphore(2)
        self.cache_lock = threading.Lock()

    def get(self, record, kind, width, height):
        path = self.directory / f'{record["id"]}-{width}x{height}.{kind}'
        if path.is_file():
            return path
        if not self.download_slots.acquire(blocking=False):
            abort(503, description="image workers busy")
        try:
            if not path.is_file():
                _, _, data, _ = fetch(record["url"], IMAGE_LIMIT,
                                      {"Accept": "image/*", "Referer": record["referer"]})
                with Image.open(io.BytesIO(data)) as source:
                    size = oriented_size(source)
                    image = ImageOps.exif_transpose(source).convert("RGBA")
                    image.thumbnail((width, height), Image.Resampling.LANCZOS)
                    rgb = Image.new("RGB", image.size, "white")
                    rgb.paste(image, mask=image.getchannel("A"))
                if not record["image_width"]:
                    remember_media_size(self.database_path, record["id"], size)
                temp_path = None
                try:
                    with NamedTemporaryFile(dir=self.directory, suffix=".part", delete=False) as output:
                        temp_path = Path(output.name)
                        if kind == "gray4":
                            output.write(gray4_bytes(rgb))
                        else:
                            rgb.save(output, format="JPEG", quality=80, optimize=True)
                    with self.cache_lock:
                        temp_path.replace(path)
                        self.evict(path)
                finally:
                    if temp_path is not None:
                        temp_path.unlink(missing_ok=True)
            return path
        finally:
            self.download_slots.release()

    def evict(self, keep):
        files = [(path.stat(), path) for path in self.directory.iterdir()
                 if path != keep and path.suffix in (".jpg", ".gray4")]
        size = sum(info.st_size for info, _ in files) + keep.stat().st_size
        if size > IMAGE_CACHE_BYTES:
            for info, path in sorted(files, key=lambda item: item[0].st_mtime):
                path.unlink(missing_ok=True)
                size -= info.st_size
                if size <= IMAGE_CACHE_BYTES:
                    break


def rss_xml(rows, sources, title, root, feed_key, mode, limit, brief=False, image_format="jpg", sizes=None):
    sizes = sizes or {}
    header = ('<?xml version="1.0" encoding="UTF-8"?>\n'
              '<rss version="2.0" xmlns:mypaper="urn:mypaper:rss:1"><channel>\n'
              f'<title>{html.escape(title)}</title><link>{html.escape(root)}</link>'
              '<description>MyPaper RSS</description>\n').encode("utf-8")
    end = b"</channel></rss>\n"
    output = bytearray(header)
    if brief:
        output.extend(b"<mypaper:brief>1</mypaper:brief>\n")
    count = 0
    # Reserve enough room for a cursor and the closing tags even at the byte cap.
    item_budget = RSS_RESPONSE_LIMIT - len(end) - 96
    for row in rows[:limit]:
        content = "" if brief else row["content_html"]
        if content:
            for image in json.loads(row["images"]):
                dest = (f'{root}/rss/{feed_key}/media/{image["id"]}.{image_format}'
                        if mode == "nas" else image["url"])
                content = image_markup(content, image, dest, sizes)
        prefix = (f'<item><title>{html.escape(row["title"])}</title>'
                  f'<link>{html.escape(row["url"])}</link>'
                  f'<guid isPermaLink="false">{row["id"]}</guid>'
                  f'<pubDate>{email.utils.formatdate(row["timestamp"], usegmt=True)}</pubDate>')
        source = sources.get(row["source"])
        if source:
            prefix += f'<source url="{html.escape(source["url"])}">{html.escape(source["name"])}</source>'
        description = f'<description><![CDATA[{content}]]></description>' if content else ""
        item = (prefix + description + "</item>\n").encode("utf-8")
        if len(output) + len(item) > item_budget:
            if count:
                break
            # A single article must still fit and advance the cursor.
            excerpt = html.escape(row["body"][:12000])
            item = (prefix + f'<description><![CDATA[{excerpt}]]></description></item>\n').encode("utf-8")
        output.extend(item)
        count += 1
    if count < len(rows) and count:
        last = rows[count - 1]
        cursor = f'{last["timestamp"]}.{last["id"]}'
        output.extend(f"<mypaper:nextCursor>{cursor}</mypaper:nextCursor>\n".encode("ascii"))
    output.extend(end)
    return bytes(output)


def create_app(data_dir, config, token, feed_key="", public_base=""):
    if not TOKEN.fullmatch(token):
        raise ValueError("set RSS_API_TOKEN to 64 lowercase hex characters")
    if feed_key and (not TOKEN.fullmatch(feed_key) or hmac.compare_digest(feed_key, token)):
        raise ValueError("RSS_FEED_KEY requires a different 64-character hex value")
    public_base = public_base.rstrip("/")
    if public_base:
        parsed = urlsplit(public_base)
        if (parsed.scheme != "https" or not parsed.hostname or parsed.username is not None
                or parsed.path or parsed.query or parsed.fragment or not re.fullmatch(
                    r"[a-zA-Z0-9.-]+(?::[0-9]{1,5})?", parsed.netloc)
                or (parsed.port is not None and not 1 <= parsed.port <= 65535)):
            raise ValueError("RSS_PUBLIC_BASE_URL must be an HTTPS origin including any public port")

    app = Flask(__name__, static_folder=None)
    data_dir.mkdir(parents=True, exist_ok=True)
    path = data_dir / "rss.sqlite3"
    initialize(path)
    media = Media(data_dir / "images", path)
    register_slot = threading.Lock()
    categories = {item["id"]: item for item in config["categories"]}

    @app.before_request
    def authenticate():
        if request.path.startswith("/v1/") and request.path != "/v1/health":
            header = request.headers.get("Authorization", "")
            if not hmac.compare_digest(header.encode("utf-8"), b"Bearer " + token.encode("ascii")):
                abort(401, description="bearer token required")

    @app.after_request
    def response_headers(response):
        response.headers["Cache-Control"] = "private, no-store"
        response.headers["X-Content-Type-Options"] = "nosniff"
        response.headers["Referrer-Policy"] = "no-referrer"
        return response

    @app.errorhandler(HTTPException)
    def api_error(error):
        return jsonify(error=error.name, message=error.description), error.code

    @app.get("/v1/health")
    def health():
        return jsonify(ok=True, service="mypaper-rss", api=1)

    @app.get("/v1/catalog")
    def catalog():
        sources = configured_sources(path, config)
        with database(path) as conn:
            status = {row["source"]: row for row in conn.execute("SELECT * FROM source_status")}
            counts = {row[0]: row[1] for row in conn.execute(
                "SELECT category, count(*) FROM articles GROUP BY category")}
        return jsonify(
            feed_path=f"/rss/{feed_key}/" if feed_key and public_base else "",
            categories=[{"id": key, "name": item["name"], "count": counts.get(key, 0)}
                        for key, item in categories.items()],
            sources=[{"id": key, "name": item["name"], "default_category": item["category"],
                      "checked_at": status[key]["checked_at"] if key in status else None,
                      "updated_at": (status[key]["updated_at"] or None) if key in status else None,
                      "error": (status[key]["error"] or None) if key in status else None}
                     for key, item in sources.items()])

    @app.post("/v1/sources")
    def add_source():
        if request.content_length is None or request.content_length > 4096:
            abort(413, description="feed request too large")
        body = request.get_json(silent=True)
        raw_url = body.get("url") if isinstance(body, dict) else None
        url = web_url(raw_url) if isinstance(raw_url, str) else ""
        if not url:
            abort(400, description="invalid feed URL")
        if not register_slot.acquire(blocking=False):
            abort(503, description="feed validation busy")
        try:
            source = next((item for item in configured_sources(path, config).values()
                           if web_url(item["url"]) == url), None)
            existing = source is not None
            if existing:
                with database(path) as conn:
                    status = conn.execute("SELECT updated_at FROM source_status WHERE source=?",
                                          (source["id"],)).fetchone()
                if status and status["updated_at"]:
                    return jsonify(ok=True, id=source["id"], name=source["name"], existing=True)
            else:
                if not categories:
                    abort(503, description="configure at least one category")
                with database(path) as conn:
                    if conn.execute("SELECT COUNT(*) FROM user_sources").fetchone()[0] >= 64:
                        abort(409, description="user source limit reached")
                category = "current_affairs" if "current_affairs" in categories else next(iter(categories))
                source = {"id": "custom-" + digest(url), "name": "", "url": url, "category": category,
                          "article_domains": [urlsplit(url).hostname]}
            try:
                count = refresh_source(path, source, config["categories"], register=not existing, verify=True)
            except (OSError, ValueError, http.client.HTTPException) as exc:
                LOG.warning("feed validation failed host=%s source=%s error=%s: %s",
                            urlsplit(url).hostname, source["id"], type(exc).__name__, exc)
                abort(422, description="unable to fetch or parse an RSS/Atom feed")
            return jsonify(ok=True, id=source["id"], name=source["name"], count=count,
                           existing=existing), 200 if existing else 201
        finally:
            register_slot.release()

    @app.get("/v1/items")
    def items():
        sources = configured_sources(path, config)
        source = request.args.get("source")
        category = request.args.get("category")
        order = request.args.get("order", "newest")
        if ((source and source not in sources) or (category and category not in categories)
                or order not in ("newest", "oldest")):
            abort(400, description="invalid source, category or order")
        cursor = parse_cursor(request.args.get("cursor"))
        limit = number("limit", 12, 1, 30)
        mode = image_mode()
        sql, values = filtered_query(source, category, cursor, order == "newest")
        with database(path) as conn:
            rows = conn.execute(sql, (*values, limit + 1)).fetchall()
        next_cursor = None
        if len(rows) > limit:
            rows = rows[:limit]
            last = rows[-1]
            next_cursor = f'{last["timestamp"]}.{last["id"]}'
        return jsonify(items=[item_object(row, mode) for row in rows], next_cursor=next_cursor)

    @app.get("/v1/items/<ident>")
    def detail(ident):
        with database(path) as conn:
            row = conn.execute("SELECT * FROM articles WHERE id=?", (ident,)).fetchone()
            if row is None:
                abort(404)
            sizes = media_sizes(conn, [row])
        return jsonify(item_object(row, image_mode(), detail=True, sizes=sizes))

    def serve_image(ident, kind, width, height):
        if not KEY.fullmatch(ident) or kind not in ("jpg", "gray4"):
            abort(404)
        with database(path) as conn:
            record = conn.execute("""SELECT media.*, media_dimensions.width AS image_width FROM media
                                     LEFT JOIN media_dimensions USING (id) WHERE media.id=?""",
                                  (ident,)).fetchone()
        if record is None:
            abort(404)
        try:
            image_path = media.get(record, kind, width, height)
            return send_file(image_path, mimetype="image/jpeg" if kind == "jpg" else "application/octet-stream")
        except (OSError, ValueError, Image.DecompressionBombError) as exc:
            LOG.info("media unavailable id=%s exception=%s", ident, type(exc).__name__)
            abort(502, description="upstream image unavailable")

    @app.get("/v1/media/<ident>.<kind>")
    def api_image(ident, kind):
        return serve_image(ident, kind, number("width", 684, 1, IMAGE_EDGE),
                           number("height", 1216, 1, IMAGE_EDGE))

    def check_feed_key(key):
        if not feed_key or not hmac.compare_digest(key.encode("utf-8"), feed_key.encode("ascii")):
            abort(404)

    @app.get("/rss/<key>/<group>.xml")
    def compat_rss(key, group):
        check_feed_key(key)
        sources = configured_sources(path, config)
        source, category, title = None, None, "全部新闻"
        if group.startswith("source-") and group[7:] in sources:
            source = group[7:]
            title = sources[source]["name"]
        elif group.startswith("category-") and group[9:] in categories:
            category = group[9:]
            title = categories[category]["name"]
        elif group != "all":
            abort(404)
        mode = image_mode()
        image_format = request.args.get("format", "jpg")
        if image_format not in ("jpg", "gray4"):
            abort(400, description="format must be jpg or gray4")
        article = request.args.get("article")
        brief = not article and number("brief", 0, 0, 1) == 1
        if mode == "nas" and not public_base and not brief:
            abort(503, description="set RSS_PUBLIC_BASE_URL or use images=source")
        with database(path) as conn:
            if article:
                if not KEY.fullmatch(article):
                    abort(400, description="invalid article")
                row = conn.execute("SELECT * FROM articles WHERE id=?", (article,)).fetchone()
                if (row is None or (source and row["source"] != source)
                        or (category and row["category"] != category)):
                    abort(404)
                rows, limit = [row], 1
            else:
                limit = number("limit", 10, 1, 20)
                sql, values = filtered_query(source, category, parse_cursor(request.args.get("cursor")), True)
                rows = conn.execute(sql, (*values, limit + 1)).fetchall()
            sizes = {} if brief else media_sizes(conn, rows[:limit])
        return Response(rss_xml(rows, sources, title, public_base, feed_key, mode, limit, brief, image_format, sizes),
                        mimetype="application/rss+xml")

    @app.get("/rss/<key>/media/<ident>.<kind>")
    def compat_image(key, ident, kind):
        check_feed_key(key)
        return serve_image(ident, kind, number("width", 684, 1, IMAGE_EDGE),
                           number("height", 1216, 1, IMAGE_EDGE))

    return app, path


def refresh_loop(path, config, interval):
    while True:
        for source in configured_sources(path, config).values():
            try:
                refresh_source(path, source, config["categories"])
            except sqlite3.Error:
                LOG.exception("database error while refreshing %s", source["id"])
        time.sleep(interval)


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    config = config_from(Path(__file__).with_name("sources.json"))
    app, path = create_app(Path(os.environ.get("RSS_DATA_DIR", "/data")), config,
                           os.environ.get("RSS_API_TOKEN", ""), os.environ.get("RSS_FEED_KEY", ""),
                           os.environ.get("RSS_PUBLIC_BASE_URL", ""))
    interval = int(os.environ.get("RSS_REFRESH_MINUTES", "15"))
    if interval <= 0:
        raise ValueError("RSS_REFRESH_MINUTES must be positive")
    threading.Thread(target=refresh_loop, args=(path, config, interval * 60), daemon=True).start()
    threading.Thread(target=image_size_loop, args=(path,), daemon=True).start()
    serve(app, host="0.0.0.0", port=8093, threads=6, channel_timeout=45)
