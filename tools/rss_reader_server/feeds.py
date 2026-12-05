import datetime as dt
import hashlib
import html
import http.client
import ipaddress
import json
import logging
import re
import socket
import sqlite3
import ssl
import time
from contextlib import contextmanager
from urllib.parse import quote, urljoin, urlsplit, urlunsplit

import feedparser
from bs4 import BeautifulSoup, NavigableString, UnicodeDammit
from lxml import etree, html as lxml_html
from readability import Document

LOG = logging.getLogger(__name__)
TLS = ssl.create_default_context()
FEED_LIMIT = 4 * 1024 * 1024
ARTICLE_LIMIT = 2 * 1024 * 1024
SOURCE_RETENTION = 120
PARSED_PER_POLL = 60
MAX_EXTRACT_PER_POLL = 4
FULLTEXT_EXTRACT_PER_POLL = 12
EXTRACT_RETRY_SECONDS = 3600
FULLTEXT_SELECTORS = {
    "sspai": ("article .article-body .article__main__content, "
              "article .article-body:has(.post__body__extend__item__content)"),
    "thepaper": 'div[class^="cententWrap__"]',
}
FULLTEXT_EXTRACTED = 2
MAX_BODY_CHARS = 24000
MAX_BODY_TAGS = 4096
CONTENT_STYLE_VERSION = 1
EXTRACT_STYLE_ATTR = "data-mypaper-style"
MAX_IMAGES = 12
REDIRECTS = {301, 302, 303, 307, 308}
DROP_TAGS = ("script", "style", "iframe", "noscript", "form", "svg", "nav", "footer")
TEXT_BREAK = ("p", "div", "section", "article", "li", "blockquote", "pre",
              "h1", "h2", "h3", "h4", "h5", "h6", "center", "ul", "ol",
              "figure", "figcaption", "br", "hr")
INLINE_TAGS = ("strong", "b", "em", "i", "span", "small", "big", "sup", "sub")
STYLE_VALUES = {
    "text-align": r"left|right|center|justify|start|end|initial|inherit|unset|match-parent",
    "font-weight": r"normal|bold|bolder|lighter|[1-9][0-9]{0,2}|1000|initial|inherit|unset",
    "font-style": r"normal|italic|oblique|initial|inherit|unset",
    "font-size": r"(?:[0-9]{1,4}(?:\.[0-9]{1,4})?|\.[0-9]{1,4})(?:%|rem|em|px|pt|pc)"
                 r"|(?:xx?-|xxx-)?(?:small|large)|medium|smaller|larger|initial|inherit|unset",
}
SCHEMA = """
CREATE TABLE IF NOT EXISTS articles (
    id TEXT PRIMARY KEY, source TEXT NOT NULL, category TEXT NOT NULL,
    title TEXT NOT NULL, url TEXT NOT NULL, timestamp INTEGER NOT NULL,
    content_html TEXT NOT NULL, body TEXT NOT NULL, images TEXT NOT NULL,
    extracted INTEGER NOT NULL, extract_attempted INTEGER NOT NULL,
    content_style_version INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS articles_time ON articles(timestamp DESC, id DESC);
CREATE INDEX IF NOT EXISTS articles_source ON articles(source, timestamp DESC, id DESC);
CREATE INDEX IF NOT EXISTS articles_category ON articles(category, timestamp DESC, id DESC);
CREATE TABLE IF NOT EXISTS source_status (
    source TEXT PRIMARY KEY, checked_at INTEGER NOT NULL, updated_at INTEGER NOT NULL,
    etag TEXT NOT NULL, last_modified TEXT NOT NULL, error TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS user_sources (
    id TEXT PRIMARY KEY, url TEXT NOT NULL UNIQUE, name TEXT NOT NULL,
    category TEXT NOT NULL, article_domain TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS media (
    id TEXT PRIMARY KEY, url TEXT NOT NULL, referer TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS media_dimensions (
    id TEXT PRIMARY KEY, width INTEGER NOT NULL, height INTEGER NOT NULL,
    checked_at INTEGER NOT NULL
);
"""


def digest(value):
    return hashlib.sha256(value.encode("utf-8")).hexdigest()[:32]


def web_url(value, base=""):
    try:
        value = str(value or "").strip()
        if not value or value.startswith("#"):
            return ""
        value = urljoin(base, value)
        parsed = urlsplit(value)
        if (len(value) <= 2048 and parsed.scheme in ("http", "https") and parsed.hostname
                and parsed.username is None and parsed.password is None
                and parsed.port in (None, 80 if parsed.scheme == "http" else 443)
                and not re.search(r"[\x00-\x20\x7f\\]", parsed.netloc)):
            # IPv6 literals use brackets and IDN names use ASCII for DNS and TLS.
            host = parsed.hostname.encode("idna").decode("ascii")
            authority = f"[{host}]" if ":" in host else host
            if parsed.port is not None:
                authority += f":{parsed.port}"
            return urlunsplit((parsed.scheme, authority,
                               quote(parsed.path, safe="/%:@!$&'()*+,;=-._~"),
                               quote(parsed.query, safe="/?%:@!$&'()*+,;=-._~"), ""))
    except (ValueError, UnicodeError):
        pass
    return ""


def host_allowed(host, domains):
    host = host.lower().rstrip(".")
    return any(host == domain or host.endswith("." + domain) for domain in domains)


def public_connections(host, port):
    candidates = dict.fromkeys(row[4][0] for row in socket.getaddrinfo(
        host, port, type=socket.SOCK_STREAM))
    public = []
    for address in candidates:
        ip = ipaddress.ip_address(address)
        ip = getattr(ip, "ipv4_mapped", None) or ip
        if ip.is_global and not (ip.is_multicast or ip.is_reserved or getattr(ip, "is_site_local", False)):
            public.append(address)
    if not public:
        raise ValueError("upstream has no public address")
    # Most NAS deployments have IPv4. Permit IPv6-only upstreams too.
    return sorted(public, key=lambda value: ":" in value)


def fetch(url, limit, headers=None, domains=None, *, prefix=False):
    options = {"User-Agent": "MyPaper-RSS/1.0", "Accept-Encoding": "identity"}
    options.update(headers or {})
    if prefix:
        options["Range"] = f"bytes=0-{limit - 1}"
    deadline = time.monotonic() + (8 if prefix else 24)

    def remaining():
        seconds = deadline - time.monotonic()
        if seconds <= 0:
            raise TimeoutError("upstream deadline")
        return min(seconds, 8)

    for _ in range(5):
        url = web_url(url)
        if not url:
            raise ValueError("invalid upstream URL")
        parsed = urlsplit(url)
        host = parsed.hostname
        if domains is not None and not host_allowed(host, domains):
            raise ValueError("article host outside source domains")
        scheme = parsed.scheme
        port = parsed.port or (443 if scheme == "https" else 80)
        addresses = public_connections(host, port)

        # Connect only to the addresses checked above. HTTP Host and TLS SNI
        # still use the original hostname, including normal certificate checks.
        def connect_public(_address, timeout, source_address):
            for address in addresses:
                try:
                    return socket.create_connection((address, port), remaining(), source_address)
                except OSError as exc:
                    error = exc
            raise error

        if scheme == "https":
            connection = http.client.HTTPSConnection(host, port, timeout=remaining(), context=TLS)
        else:
            connection = http.client.HTTPConnection(host, port, timeout=remaining())
        connection._create_connection = connect_public
        try:
            path = parsed.path or "/"
            if parsed.query:
                path += "?" + parsed.query
            connection.request("GET", path, headers=options)
            network_socket = connection.sock
            network_socket.settimeout(remaining())
            with connection.getresponse() as response:
                if response.status in REDIRECTS:
                    location = response.getheader("Location")
                    if not location:
                        raise ValueError("empty redirect")
                    url = urljoin(url, location)
                    continue
                if response.status == 304:
                    return response.status, response.headers, b"", url
                if prefix and response.status in (200, 206):
                    data = bytearray()
                    while len(data) < limit:
                        network_socket.settimeout(remaining())
                        chunk = response.read1(min(65536, limit - len(data)))
                        if not chunk:
                            break
                        data.extend(chunk)
                    return response.status, response.headers, bytes(data), url
                if response.status != 200:
                    raise OSError(f"upstream HTTP {response.status}")
                size = response.getheader("Content-Length")
                if size and int(size) > limit:
                    raise ValueError("upstream payload too large")
                data = bytearray()
                while len(data) <= limit:
                    network_socket.settimeout(remaining())
                    chunk = response.read1(min(65536, limit + 1 - len(data)))
                    if not chunk:
                        return response.status, response.headers, bytes(data), url
                    data.extend(chunk)
                raise ValueError("upstream payload too large")
        finally:
            connection.close()
    raise ValueError("too many upstream redirects")


def soup(markup):
    return BeautifulSoup(markup, "html.parser")


def plain(value):
    text = soup(str(value or "")).get_text(" ", strip=True)
    return " ".join("".join(c for c in text if ord(c) >= 32 or c in "\r\n\t").split())


def image_size_attributes(width, height):
    values = (str(width), str(height))
    if all(re.fullmatch(r"[1-9][0-9]{0,4}", value) and int(value) <= 32767 for value in values):
        return f' width="{values[0]}" height="{values[1]}"'
    return ""


def safe_style(node, style_attribute):
    declarations = {}
    align = node.get("align", "").strip().lower()
    if re.fullmatch(STYLE_VALUES["text-align"], align):
        declarations["text-align"] = (align, False)
    for entry in node.get(style_attribute, "").lower().split(";"):
        name, sep, value = entry.partition(":")
        name = name.strip()
        pattern = STYLE_VALUES.get(name)
        if not sep or not pattern:
            continue
        value, bang, modifier = value.partition("!")
        value = value.strip()
        important = bool(bang and modifier.strip() == "important")
        if ((bang and not important) or not re.fullmatch(pattern, value) or
                (not important and declarations.get(name, ("", False))[1])):
            continue
        declarations[name] = (value, important)
    return ";".join(name + ":" + value + ("!important" if important else "")
                    for name, (value, important) in declarations.items())


def normalized_content(markup, base, extra_images=(), *, style_attribute="style"):
    document = soup(markup)
    for tag in document.find_all(DROP_TAGS):
        tag.decompose()
    parts, lines, images = [], [], {}
    remaining = MAX_BODY_CHARS
    tags_left = MAX_BODY_TAGS
    last = "\n"

    def line_break():
        nonlocal last
        if last != "\n":
            lines.append("\n")
            last = "\n"

    def add_image(node):
        raw = node.get("data-original") or node.get("data-src") or node.get("src")
        url = web_url(raw, base)
        if url and url not in images and len(images) < MAX_IMAGES:
            images[url] = plain(node.get("alt"))[:200]
            size = image_size_attributes(node.get("width"), node.get("height"))
            parts.append(f'<img src="{html.escape(url, quote=True)}"{size} alt="{html.escape(images[url], quote=True)}">')

    def append(node, depth):
        nonlocal remaining, tags_left, last
        if not remaining or depth > 64:
            return
        if type(node) is NavigableString:
            value = re.sub(r"\s+", " ", str(node))
            value = "".join(c for c in value if ord(c) >= 32)
            if last in (" ", "\n"):
                value = value.lstrip()
            value = value[:remaining]
            if value:
                parts.append(html.escape(value))
                lines.append(value)
                last = value[-1]
                remaining -= len(value)
            return
        name = getattr(node, "name", None)
        if not name:
            return
        if name == "img":
            add_image(node)
            return
        block = name in TEXT_BREAK
        if block:
            line_break()
        style = safe_style(node, style_attribute)
        emit = tags_left > 0 and (block or name in INLINE_TAGS or bool(style))
        tag = name if block or name in INLINE_TAGS else "span"
        if emit:
            tags_left -= 1
            attrs = f' style="{html.escape(style, quote=True)}"' if style else ""
            parts.append(f"<{tag}{attrs}>")
        if name not in ("br", "hr"):
            for child in node.children:
                append(child, depth + 1)
            if emit:
                parts.append(f"</{tag}>")
            elif block:
                parts.append("<br>")
        if block:
            line_break()

    append(document, 0)
    for raw in extra_images:
        url = web_url(raw, base)
        if url and url not in images and len(images) < MAX_IMAGES:
            images[url] = ""
            parts.append(f'<img src="{html.escape(url, quote=True)}" alt="">')
    return "".join(parts), "\n".join(line.strip() for line in "".join(lines).split("\n")).strip(), list(images)


def category_for(entry, title, source, categories):
    tags = " ".join(str(tag.get("term", "")) for tag in entry.get("tags", []))
    # Prefer specific topics over broad defaults. An item belongs to one category.
    priority = ("politics", "history", "humanities", "finance", "technology")
    ranked = sorted(categories, key=lambda c: priority.index(c["id"]) if c["id"] in priority else len(priority))
    corpus = (title + " " + tags).casefold()
    for group in ranked:
        if any(keyword.casefold() in corpus for keyword in group["keywords"]):
            return group["id"]
    return source["category"]


@contextmanager
def database(path):
    conn = sqlite3.connect(path, timeout=5)
    conn.row_factory = sqlite3.Row
    try:
        with conn:
            yield conn
    finally:
        conn.close()


def initialize(path):
    with database(path) as conn:
        conn.execute("PRAGMA journal_mode=WAL")
        conn.executescript(SCHEMA)
        version = conn.execute("PRAGMA user_version").fetchone()[0]
        if version == 0:
            # Upgrade cached summaries and generic extractions without waiting
            # for the previous version's retry window to expire.
            conn.execute("UPDATE articles SET extract_attempted=0 WHERE source='sspai' AND extracted < ?",
                         (FULLTEXT_EXTRACTED,))
        if version < 2:
            columns = {row["name"] for row in conn.execute("PRAGMA table_info(articles)")}
            if "content_style_version" not in columns:
                conn.execute("ALTER TABLE articles ADD COLUMN content_style_version INTEGER NOT NULL DEFAULT 0")
            conn.execute("UPDATE articles SET extract_attempted=0 WHERE extracted > 0 AND content_style_version=0")
        if version < 3:
            # Re-ingest current entries with the corrected feed decoder even
            # when the upstream feed has not changed since the last request.
            conn.execute("UPDATE source_status SET etag='', last_modified=''")
            conn.execute("PRAGMA user_version=3")


def timestamp_for(entry, now, previous):
    when = entry.get("published_parsed") or entry.get("updated_parsed")
    if when:
        try:
            return int(dt.datetime(*when[:6], tzinfo=dt.timezone.utc).timestamp())
        except (ValueError, OverflowError, OSError):
            pass
    return previous["timestamp"] if previous else now


class ArticleDocument(Document):
    def get_clean_html(self):
        # Keep formatting attributes until normalized_content applies its allowlist.
        return etree.tostring(self.html, encoding="unicode", method="html")


def extract_article(url, source, images, selector=None):
    _, headers, page, final_url = fetch(url, ARTICLE_LIMIT, domains=source["article_domains"])
    content_type = headers.get("Content-Type", "")
    if "html" not in content_type.lower():
        raise ValueError("article response is not HTML")
    declared = re.search(r'charset\s*=\s*"?([a-z0-9_-]+)', content_type, re.I)
    encodings = [declared[1]] if declared else []
    markup = UnicodeDammit(page, known_definite_encodings=encodings, is_html=True).unicode_markup
    if not markup:
        raise ValueError("article encoding unavailable")
    if selector:
        body = soup(markup).select_one(selector)
        if body is None:
            raise ValueError("article body not found")
        return normalized_content(str(body), final_url, images)

    # Readability's initial cleaner removes inline CSS. Carry only the allowed
    # declarations through extraction and validate them again when emitting HTML.
    document = lxml_html.fromstring(markup)
    for node in document.iter():
        if not isinstance(node.tag, str):
            continue
        node.attrib.pop(EXTRACT_STYLE_ATTR, None)
        style = safe_style(node, "style")
        if style:
            node.set(EXTRACT_STYLE_ATTR, style)
    markup = ArticleDocument(etree.tostring(document, encoding="unicode", method="html")).summary()
    return normalized_content(markup, final_url, images, style_attribute=EXTRACT_STYLE_ATTR)


def image_records(images, referer):
    return [{"id": digest(image + "\n" + referer), "url": image, "referer": referer}
            for image in images]


def register_media(conn, media):
    conn.executemany("INSERT OR IGNORE INTO media VALUES (?,?,?)",
                     [(item["id"], item["url"], item["referer"]) for item in media])


def refresh_fulltext(path, source, now, selector):
    # Include archived entries and entries seen during a previous poll with a
    # partial extraction. This also runs after a conditional HTTP 304.
    with database(path) as conn:
        pending = conn.execute(
            """SELECT id, url, images, body, extracted, content_style_version FROM articles
               WHERE source=? AND extract_attempted <= ? AND url != '' AND (
                   (? AND extracted < ?) OR (extracted > 0 AND content_style_version < ?))
               ORDER BY timestamp DESC, id DESC LIMIT ?""",
            (source["id"], now - EXTRACT_RETRY_SECONDS, bool(selector), FULLTEXT_EXTRACTED,
             CONTENT_STYLE_VERSION, FULLTEXT_EXTRACT_PER_POLL if selector else MAX_EXTRACT_PER_POLL)).fetchall()
    completed = 0
    for article in pending:
        url = article["url"]
        try:
            images = [item["url"] for item in json.loads(article["images"])]
            content, text, images = extract_article(url, source, images, selector)
            if not text or (article["extracted"] and article["content_style_version"] < CONTENT_STYLE_VERSION
                            and len(text) < len(article["body"]) * 0.9):
                raise ValueError("replacement article body is incomplete")
            media = image_records(images, url)
            with database(path) as conn:
                register_media(conn, media)
                conn.execute("""UPDATE articles SET content_html=?, body=?, images=?, extracted=?,
                               extract_attempted=?, content_style_version=? WHERE id=?""",
                             (content, text, json.dumps(media, ensure_ascii=False),
                              FULLTEXT_EXTRACTED if selector else article["extracted"], now,
                              CONTENT_STYLE_VERSION, article["id"]))
            completed += 1
        except (OSError, ValueError, http.client.HTTPException) as exc:
            LOG.info("full article unavailable source=%s id=%s: %s",
                     source["id"], article["id"], type(exc).__name__)
            with database(path) as conn:
                conn.execute("UPDATE articles SET extract_attempted=? WHERE id=?", (now, article["id"]))
    if pending:
        LOG.info("full articles source=%s completed=%d attempted=%d", source["id"], completed, len(pending))


def read_entry(entry, source, categories, feed_url, old, now, budget, fulltext):
    title = plain(entry.get("title"))[:400]
    url = web_url(entry.get("link"), feed_url)
    identity = entry.get("id") or url or title
    if not title or not identity:
        return None
    key = digest(source["id"] + "\n" + str(identity))
    previous = old.get(key)
    extra_images = [item.get("url") for item in entry.get("media_thumbnail", [])]
    extra_images += [item.get("url") for item in entry.get("media_content", [])
                     if item.get("medium") == "image" or str(item.get("type")).startswith("image/")]
    extra_images += [item.get("href") for item in entry.get("enclosures", [])
                     if str(item.get("type")).startswith("image/")]
    raw = next((part.get("value") for part in entry.get("content", []) if part.get("value")),
               entry.get("summary", ""))
    content, body, images = normalized_content(raw, url or feed_url, extra_images)
    attempted = previous["extract_attempted"] if previous else 0
    extracted = 0
    style_version = CONTENT_STYLE_VERSION
    if previous and previous["extracted"] and (
            len(previous["body"]) > len(body) or
            (fulltext and previous["extracted"] == FULLTEXT_EXTRACTED)):
        content, body = previous["content_html"], previous["body"]
        images = [item["url"] for item in json.loads(previous["images"])]
        extracted = previous["extracted"]
        style_version = previous["content_style_version"]
    elif (not fulltext and url and len(body) < 180 and budget[0] > 0
          and now - attempted >= EXTRACT_RETRY_SECONDS
          and host_allowed(urlsplit(url).hostname, source["article_domains"])):
        attempted = now
        budget[0] -= 1
        try:
            candidate = extract_article(url, source, images)
            if len(candidate[1]) > len(body):
                content, body, images = candidate
                extracted = 1
        except Exception as exc:
            LOG.info("article extraction unavailable source=%s id=%s: %s",
                     source["id"], key, type(exc).__name__)
    media = image_records(images, url or feed_url)
    return (key, source["id"], category_for(entry, title, source, categories),
            title, url, timestamp_for(entry, now, previous), content, body, media, extracted, attempted,
            style_version)


def parse_thepaper_entries(data):
    payload = json.loads(data)
    if not isinstance(payload, dict) or payload.get("resultCode") != 1:
        raise ValueError("The Paper returned an unsuccessful response")
    listing = payload.get("data")
    rows = listing.get("editorHandpicked") if isinstance(listing, dict) else None
    if not isinstance(rows, list):
        raise ValueError("The Paper editorial list is missing")

    entries = []
    for row in rows[:PARSED_PER_POLL]:
        if (not isinstance(row, dict) or str(row.get("isOutForward", "0")) != "0"
                or row.get("paywalled") is True):
            continue
        article_id = str(row.get("contId", ""))
        title = row.get("name")
        if not re.fullmatch(r"[1-9][0-9]{0,19}", article_id) or not isinstance(title, str) or not title.strip():
            continue
        try:
            timestamp = int(row.get("pubTimeLong", 0))
            if timestamp <= 0:
                continue
            published = dt.datetime.fromtimestamp(timestamp / 1000, dt.timezone.utc)
        except (TypeError, ValueError, OverflowError, OSError):
            continue
        link = f"https://www.thepaper.cn/newsDetail_forward_{article_id}"
        entry = {"id": link, "link": link, "title": title, "published_parsed": published.utctimetuple()}
        description = row.get("summary")
        if isinstance(description, str):
            entry["summary"] = description
        cover = row.get("pic") or row.get("smallPic")
        if isinstance(cover, str):
            entry["media_thumbnail"] = [{"url": cover}]
        node = row.get("nodeInfo")
        if isinstance(node, dict) and isinstance(node.get("name"), str):
            entry["tags"] = [{"term": node["name"]}]
        entries.append(entry)
    return entries


def configured_sources(path, config):
    sources = {item["id"]: item for item in config["sources"]}
    builtin_urls = {web_url(item["url"]) for item in sources.values()}
    categories = {item["id"] for item in config["categories"]}
    with database(path) as conn:
        for row in conn.execute("SELECT * FROM user_sources ORDER BY id"):
            if row["id"] not in sources and row["url"] not in builtin_urls and row["category"] in categories:
                sources[row["id"]] = {"id": row["id"], "url": row["url"], "name": row["name"],
                                      "category": row["category"], "article_domains": [row["article_domain"]]}
    return sources


def refresh_source(path, source, categories, *, register=False, verify=False):
    source_id = source["id"]
    source_format = source.get("format", "rss")
    selector = FULLTEXT_SELECTORS.get(source_format if source_format != "rss" else source_id)
    now = int(time.time())
    with database(path) as conn:
        status = conn.execute("SELECT * FROM source_status WHERE source=?", (source_id,)).fetchone()
        old = {row["id"]: row for row in conn.execute(
            "SELECT * FROM articles WHERE source=?", (source_id,))}
    conditional = {}
    if status and old:
        if status["etag"]:
            conditional["If-None-Match"] = status["etag"]
        if status["last_modified"]:
            conditional["If-Modified-Since"] = status["last_modified"]
    try:
        code, headers, data, final = fetch(source["url"], FEED_LIMIT, conditional)
        if code == 304:
            if register:
                raise ValueError("received 304 during initial feed validation")
            with database(path) as conn:
                conn.execute("UPDATE source_status SET checked_at=?, updated_at=?, error='' WHERE source=?",
                             (now, now, source_id))
            return
        if source_format == "thepaper":
            entries = parse_thepaper_entries(data)
        else:
            content_type = headers.get("Content-Type", "")
            if not re.search(r"(?:^|;)\s*charset\s*=", content_type, re.I):
                # With a Content-Location but no Content-Type, feedparser
                # defaults XML without a declaration to ISO-8859-1.
                # application/xml preserves XML's normal UTF-8 default.
                content_type = "application/xml"
            feed = feedparser.parse(data, sanitize_html=False, response_headers={
                "content-location": final, "content-type": content_type,
            })
            entries = feed.entries
            if register:
                if not feed.version:
                    raise ValueError(f"feed format is not RSS or Atom (content-type={headers.get('Content-Type', '')})")
                host = urlsplit(final).hostname
                source["name"] = plain(feed.feed.get("title"))[:120] or host
                source["article_domains"] = [host]
        budget = [0 if register or verify else MAX_EXTRACT_PER_POLL]
        latest = {}
        for entry in entries[:PARSED_PER_POLL]:
            article = read_entry(entry, source, categories, final, old, now, budget, selector is not None)
            if article:
                latest.setdefault(article[0], article)
        if not latest:
            raise ValueError("upstream feed has no readable entries")
        with database(path) as conn:
            if register:
                conn.execute("INSERT INTO user_sources VALUES (?,?,?,?,?)",
                             (source_id, source["url"], source["name"], source["category"],
                              source["article_domains"][0]))
            for article in latest.values():
                media = article[8]
                conn.execute("""INSERT OR REPLACE INTO articles
                             (id, source, category, title, url, timestamp, content_html, body, images,
                              extracted, extract_attempted, content_style_version) VALUES (?,?,?,?,?,?,?,?,?,?,?,?)""",
                             (*article[:8], json.dumps(media, ensure_ascii=False), *article[9:]))
                register_media(conn, media)
            conn.execute("""DELETE FROM articles WHERE source=? AND id NOT IN
                         (SELECT id FROM articles WHERE source=? ORDER BY timestamp DESC,id DESC LIMIT ?)""",
                         (source_id, source_id, SOURCE_RETENTION))
            conn.execute("""DELETE FROM media WHERE id NOT IN (
                         SELECT json_extract(image.value, '$.id') FROM articles, json_each(articles.images) AS image
                         )""")
            conn.execute("DELETE FROM media_dimensions WHERE id NOT IN (SELECT id FROM media)")
            conn.execute("INSERT OR REPLACE INTO source_status VALUES (?,?,?,?,?,?)",
                         (source_id, now, now, headers.get("ETag", ""), headers.get("Last-Modified", ""), ""))
        LOG.info("feed updated source=%s articles=%d", source_id, len(latest))
        return len(latest)
    except Exception as exc:
        if register or verify:
            raise
        LOG.warning("feed refresh failed source=%s error=%s", source_id, exc)
        with database(path) as conn:
            conn.execute("""INSERT INTO source_status VALUES (?,?,0,'','',?)
                         ON CONFLICT(source) DO UPDATE SET checked_at=excluded.checked_at, error=excluded.error""",
                         (source_id, now, type(exc).__name__))
    finally:
        if not verify:
            refresh_fulltext(path, source, now, selector)
