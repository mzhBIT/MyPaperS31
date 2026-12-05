import io
import json
import struct
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from PIL import Image

from app import config_from, create_app, image_header_size, probe_media_sizes
from feeds import configured_sources, database, initialize, normalized_content, public_connections, refresh_source

TOKEN = "a" * 64
FEED_KEY = "b" * 64
ORIGIN = "https://reader.example.test:18593"
ARTICLE_URL = "https://www.ithome.com/one"
IMAGE_URL = "https://img.example.test/a.png?x=1&y=2"
RSS = b"""<rss version="2.0"><channel><title>Test</title>
<item><title>One</title><guid>one</guid><link>https://www.ithome.com/one</link>
<pubDate>Tue, 01 Dec 2026 02:00:00 GMT</pubDate><category>history-test</category>
<description><![CDATA[<p>Hello <strong>world</strong></p><img src="https://img.example.test/a.png?x=1&amp;y=2"><img alt="empty">]]></description></item>
</channel></rss>"""
ATOM = b"""<feed xmlns="http://www.w3.org/2005/Atom"><title>Test</title>
<entry><id>two</id><title>Two</title><link href="https://sspai.com/post/two"/>
<published>2026-12-01T01:00:00+00:00</published>
<content type="html">&lt;p&gt;Another article.&lt;/p&gt;</content></entry></feed>"""


class ServerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.config = config_from(Path(__file__).with_name("sources.json"))
        for category in self.config["categories"]:
            if category["id"] == "history":
                category["keywords"].append("history-test")
        app, self.path = create_app(Path(self.tmp.name), self.config, TOKEN, FEED_KEY, ORIGIN)
        self.client = app.test_client()
        self.auth = {"Authorization": f"Bearer {TOKEN}"}
        for index, feed in [(0, RSS), (2, ATOM)]:
            with patch("feeds.fetch", side_effect=[
                (200, {"ETag": "fixture"}, feed, self.config["sources"][index]["url"]), OSError("offline")
            ]):
                refresh_source(self.path, self.config["sources"][index], self.config["categories"])

    def api(self, path):
        return self.client.get("/v1/" + path, headers=self.auth)

    def test_device_source_is_committed_only_after_validation_and_refreshes(self):
        url = "https://publisher.example.org/feed.xml"
        endpoint = "/v1/sources"
        self.assertEqual(self.client.post(endpoint, json={"url": url}).status_code, 401)
        self.assertEqual(self.client.post(endpoint, headers={"Authorization": "Bearer " + FEED_KEY},
                                          json={"url": url}).status_code, 401)
        with patch("feeds.fetch", return_value=(200, {}, b"<html>not a feed</html>", url)):
            failed = self.client.post(endpoint, headers=self.auth, json={"url": url})
        self.assertEqual(failed.status_code, 422)
        with database(self.path) as conn:
            self.assertEqual(conn.execute("SELECT COUNT(*) FROM user_sources").fetchone()[0], 0)
            self.assertEqual(conn.execute("SELECT COUNT(*) FROM articles").fetchone()[0], 2)
        self.assertEqual(len(configured_sources(self.path, self.config)), 4)

        feed = RSS.replace(b"2026 02:00", b"2026 09:00")
        with patch("feeds.fetch", return_value=(200, {"ETag": "initial"}, feed, url)) as fetch:
            added = self.client.post(endpoint, headers=self.auth, json={"url": url})
            duplicate = self.client.post(endpoint, headers=self.auth, json={"url": url})
            self.assertEqual(fetch.call_count, 1)
        self.assertEqual(added.status_code, 201)
        source_id = added.json["id"]
        self.assertEqual(duplicate.json["id"], source_id)
        self.assertTrue(duplicate.json["existing"])

        app, _ = create_app(Path(self.tmp.name), self.config, TOKEN, FEED_KEY, ORIGIN)
        self.client = app.test_client()
        catalog = self.api("catalog").json
        self.assertEqual(catalog["feed_path"], f"/rss/{FEED_KEY}/")
        self.assertIn(source_id, {source["id"] for source in catalog["sources"]})
        self.assertEqual(self.api("items?source=" + source_id).json["items"][0]["title"], "One")
        for group in ("all", "category-history", "source-" + source_id):
            xml = ET.fromstring(self.client.get(f"/rss/{FEED_KEY}/{group}.xml?brief=1").data)
            first = xml.find("./channel/item")
            self.assertEqual(first.findtext("source"), "Test")
            self.assertEqual(first.findtext("pubDate"), "Tue, 01 Dec 2026 09:00:00 GMT")

        source = configured_sources(self.path, self.config)[source_id]
        fresh = feed.replace(b"<title>One</title>", b"<title>Updated</title>")
        with patch("feeds.fetch", return_value=(200, {"ETag": "fresh"}, fresh, url)):
            refresh_source(self.path, source, self.config["categories"])
        self.assertEqual(self.api("items?source=" + source_id).json["items"][0]["title"], "Updated")

    def test_sort_filter_cursor_and_detail(self):
        self.assertEqual(self.client.get("/v1/items").status_code, 401)
        response = self.api("items?limit=1").json
        first = response["items"][0]
        self.assertEqual(first["title"], "One")
        self.assertEqual(first["category"], "history")
        self.assertEqual(len(self.api("items?category=history").json["items"]), 1)
        self.assertEqual(self.api("items?order=oldest").json["items"][0]["title"], "Two")
        self.assertEqual(self.api("items?cursor=" + response["next_cursor"]).json["items"][0]["title"], "Two")
        self.assertEqual(self.api("items?category=invalid").status_code, 400)
        detail = self.api("items/" + first["id"]).json
        direct = self.api("items/" + first["id"] + "?images=source").json
        self.assertEqual(detail["body"], "Hello world")
        self.assertEqual(len(detail["image_media"]), 1)
        self.assertEqual(direct["image_media"][0]["url"], IMAGE_URL)
        self.assertIn("/v1/media/", detail["body_html"])
        self.assertNotIn("img.example", detail["body_html"])

    def test_cached_image_gray4_and_rss(self):
        rss_path = f"/rss/{FEED_KEY}/category-history.xml"
        response = self.client.get(rss_path)
        self.assertEqual(response.status_code, 200)
        xml = ET.fromstring(response.data)
        content = xml.findtext("./channel/item/description")
        self.assertIn(f'{ORIGIN}/rss/{FEED_KEY}/media/', content)
        self.assertIn(".jpg", content)
        gray = self.client.get(rss_path + "?format=gray4")
        self.assertIn(".gray4", ET.fromstring(gray.data).findtext("./channel/item/description"))
        direct = self.client.get(rss_path + "?images=source&format=gray4")
        self.assertIn("img.example.test", direct.text)
        self.assertNotIn(".gray4", direct.text)
        self.assertEqual(self.client.get(rss_path + "?format=invalid").status_code, 400)
        self.assertEqual(self.client.get("/rss/wrong/all.xml").status_code, 404)

        record = self.api("items").json["items"][0]["cover_media"]
        png = io.BytesIO()
        image = Image.new("L", (3, 1))
        image.putdata([0, 128, 255])
        image.save(png, format="PNG")
        with patch("app.fetch", return_value=(200, {}, png.getvalue(), IMAGE_URL)) as mocked:
            for _ in range(2):
                result = self.client.get(record["gray4"], headers=self.auth)
                self.assertEqual(result.status_code, 200)
                self.assertEqual(struct.unpack(">4sHH", result.data[:8]), (b"G4Z1", 3, 1))
                self.assertEqual(zlib.decompress(result.data[8:]), b"\x08\xff")
                result.close()
            self.assertEqual(mocked.call_count, 1)
            self.assertEqual(mocked.call_args.args[0], IMAGE_URL)
            media_url = "/rss/" + FEED_KEY + "/media/" + record["id"]
            with self.client.get(media_url + ".gray4?width=2&height=1") as gray:
                self.assertEqual(gray.status_code, 200)
                self.assertEqual(struct.unpack(">4sHH", gray.data[:8]), (b"G4Z1", 2, 1))
            with self.client.get(media_url + ".jpg") as jpeg:
                self.assertEqual(jpeg.status_code, 200)
                self.assertTrue(jpeg.data.startswith(bytes((0xff, 0xd8))))
            self.assertEqual(self.client.get(media_url.replace(FEED_KEY, "wrong") + ".gray4").status_code, 404)
        self.assertEqual(self.client.get(record["gray4"]).status_code, 401)
        self.assertEqual(self.api("media/" + "0" * 32 + ".jpg").status_code, 404)

    def test_failed_source_keeps_last_items(self):
        with patch("feeds.fetch", side_effect=TimeoutError):
            refresh_source(self.path, self.config["sources"][0], self.config["categories"])
        status = self.api("catalog").json["sources"][0]
        self.assertEqual(status["error"], "TimeoutError")
        self.assertIsNotNone(status["updated_at"])
        self.assertEqual(len(self.api("items?source=ithome").json["items"]), 1)

    def test_full_text_extraction_from_encoded_html(self):
        body = ('Chinese full-text extraction needs decoded HTML with several meaningful words. '
                '本段文字应该由服务端补齐。 ') * 10
        page = ('<html><head><meta charset="UTF-8"></head><body><article><p>' + body
                + '</p></article></body></html>').encode('utf-8')
        source = self.config['sources'][0]
        with database(self.path) as conn:
            conn.execute('UPDATE articles SET extract_attempted=0 WHERE source=?', (source['id'],))
        with patch('feeds.fetch', side_effect=[
            (200, {}, RSS, source['url']),
            (200, {'Content-Type': 'text/html; charset=utf-8'}, page, ARTICLE_URL)
        ]):
            refresh_source(self.path, source, self.config['categories'])
        item = self.api('items?source=ithome').json['items'][0]
        self.assertIn('本段文字应该由服务端补齐', self.api('items/' + item['id']).json['body'])

    def test_sspai_long_summary_backfill_after_not_modified(self):
        source = self.config["sources"][2]
        url = "https://sspai.com/post/two"
        # Simulate an upgraded NAS with a long summary and a recent attempt.
        with database(self.path) as conn:
            conn.execute("UPDATE articles SET body=?, content_html=?, extract_attempted=? WHERE source=?",
                         ("Teaser " * 60, "Teaser " * 60, 2**31, source["id"]))
            conn.execute("PRAGMA user_version=0")
        initialize(self.path)
        page = b"""<article class="normal-article">
            <div class="article-body"><div class="article__main__content">
            <p>Real first paragraph.</p><p>Real concluding paragraph.</p>
            <img data-src="/actual.png" alt="Image">
            </div></div>
            <section>Unrelated recommendations</section>
            </article>"""
        with patch("feeds.fetch", side_effect=[
            (304, {}, b"", source["url"]),
            (200, {"Content-Type": "text/html; charset=utf-8"}, page, url)
        ]) as fetch:
            refresh_source(self.path, source, self.config["categories"])
            self.assertEqual(fetch.call_args.args[0], url)
        item = self.api("items?source=sspai").json["items"][0]
        body = self.api("items/" + item["id"]).json
        self.assertEqual(body["body"], "Real first paragraph.\nReal concluding paragraph.")
        self.assertEqual(body["image_media"][0]["cdn_url"], "https://sspai.com/actual.png")
        self.assertNotIn("Unrelated recommendations", body["body"])
        # A fresh RSS summary cannot replace the extracted paragraphs.
        with patch("feeds.fetch", return_value=(200, {}, ATOM, source["url"])) as fetch:
            refresh_source(self.path, source, self.config["categories"])
            self.assertEqual(fetch.call_count, 1)
        self.assertEqual(self.api("items/" + item["id"]).json["body"], body["body"])

    def test_sspai_morning_paper_and_subscriber_preview(self):
        source = self.config["sources"][2]
        url = "https://sspai.com/post/two"
        preview = b"""<article><div class="wangEditor-txt">Subscribers only</div></article>"""
        with database(self.path) as conn:
            before = conn.execute("SELECT body FROM articles WHERE source='sspai'").fetchone()[0]
        with patch("feeds.fetch", side_effect=[
            (304, {}, b"", source["url"]),
            (200, {"Content-Type": "text/html; charset=utf-8"}, preview, url)
        ]):
            refresh_source(self.path, source, self.config["categories"])
        with database(self.path) as conn:
            self.assertEqual(conn.execute(
                "SELECT body FROM articles WHERE source='sspai'").fetchone()[0], before)
            conn.execute("UPDATE articles SET extract_attempted=0 WHERE source='sspai'")
        morning = b"""<article><header>Intro outside the body</header>
            <div class="article-body">
              <div class="post__body__extend__item__content"><p>First story.</p></div>
              <div class="post__body__extend__item__content"><p>Second story.</p></div>
            </div><footer>Editorial footer</footer></article>"""
        with patch("feeds.fetch", side_effect=[
            (304, {}, b"", source["url"]),
            (200, {"Content-Type": "text/html; charset=utf-8"}, morning, url)
        ]):
            refresh_source(self.path, source, self.config["categories"])
        item = self.api("items?source=sspai").json["items"][0]
        self.assertEqual(self.api("items/" + item["id"]).json["body"], "First story.\nSecond story.")

    def test_thepaper_editorial_list_feeds_and_body(self):
        source = next(item for item in self.config["sources"] if item["id"] == "thepaper")
        detail_url = "https://www.thepaper.cn/newsDetail_forward_12345"
        cover = "https://imgpai.thepaper.cn/cover.png"
        article = {"contId": "12345", "name": "示例时事", "pubTimeLong": 1796097600000,
                   "isOutForward": "0", "pic": cover, "nodeInfo": {"name": "地方报道"}}
        listing = json.dumps({"resultCode": 1, "data": {"editorHandpicked": [
            article, dict(article, contId=12346, isOutForward="1"),
            dict(article, contId=12347, paywalled=True),
            dict(article, contId=12348, pubTimeLong="bad"),
        ], "hotNews": [dict(article, contId=12349)]}}).encode()
        page = b"""<header>Page navigation</header><div class="cententWrap__hash">
            <p>First paragraph.</p><img src="/actual.png"><p>Full story ends here.</p>
            </div><aside>Unrelated recommendation</aside>"""
        list_response = (200, {"ETag": "editorial"}, listing, source["url"])
        with patch("feeds.fetch", side_effect=[
            list_response, (200, {"Content-Type": "text/html; charset=utf-8"}, page, detail_url),
        ]) as fetch:
            refresh_source(self.path, source, self.config["categories"])
            self.assertEqual(fetch.call_args.args[0], detail_url)
            self.assertEqual(fetch.call_args.kwargs["domains"], ["thepaper.cn"])
            self.assertEqual(fetch.call_count, 2)

        items = self.api("items?source=thepaper").json["items"]
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0]["category"], "current_affairs")
        self.assertEqual(items[0]["link"], detail_url)
        detail = self.api("items/" + items[0]["id"]).json
        self.assertEqual(detail["body"], "First paragraph.\nFull story ends here.")
        self.assertEqual(detail["image_media"][0]["cdn_url"], "https://www.thepaper.cn/actual.png")

        for feed in ("source-thepaper", "all", "category-current_affairs"):
            response = self.client.get(f"/rss/{FEED_KEY}/{feed}.xml?brief=1")
            self.assertEqual(response.status_code, 200)
            item = ET.fromstring(response.data).find(f"./channel/item[guid='{items[0]['id']}']")
            self.assertEqual(item.findtext("source"), "澎湃新闻")
            self.assertEqual(item.findtext("pubDate"), "Tue, 01 Dec 2026 04:00:00 GMT")
        response = self.client.get(
            f"/rss/{FEED_KEY}/source-thepaper.xml?article={items[0]['id']}&format=gray4")
        self.assertIn(".gray4", response.get_data(as_text=True))

        with patch("feeds.fetch", return_value=list_response) as fetch:
            refresh_source(self.path, source, self.config["categories"])
            self.assertEqual(fetch.call_count, 1)
        self.assertEqual(self.api("items/" + items[0]["id"]).json["body"], detail["body"])

    def test_rss_emits_declared_and_probed_image_sizes(self):
        source = self.config["sources"][0]
        updated = RSS.replace(b'x=1&amp;y=2"', b'x=1&amp;y=2" width="40" height="20"')
        with patch("feeds.fetch", return_value=(200, {}, updated, source["url"])):
            refresh_source(self.path, source, self.config["categories"])
        rss = f"/rss/{FEED_KEY}/source-ithome.xml"
        initial = ET.fromstring(self.client.get(rss + "?format=gray4").data)
        self.assertIn('width="40" height="20"', initial.findtext("./channel/item/description"))

        jpeg = io.BytesIO()
        exif = Image.Exif()
        exif[274] = 6
        Image.new("RGB", (80, 40)).save(jpeg, "JPEG", exif=exif)
        with patch("app.fetch", return_value=(206, {}, jpeg.getvalue()[:660], IMAGE_URL)) as fetch:
            self.assertEqual(probe_media_sizes(self.path), 1)
            self.assertEqual(probe_media_sizes(self.path), 0)
            self.assertTrue(fetch.call_args.kwargs["prefix"])
        for query in ("?format=gray4", "?images=source"):
            xml = ET.fromstring(self.client.get(rss + query).data)
            body = xml.findtext("./channel/item/description")
            self.assertIn('width="40" height="80"', body)
            self.assertNotIn('height="20"', body)
            self.assertEqual(body.count("width="), 1)

    def test_partial_png_and_webp_headers(self):
        for image_format, end in (("PNG", 64), ("WEBP", 30)):
            image = io.BytesIO()
            Image.new("RGB", (101, 67), "gray").save(image, image_format)
            prefix = image.getvalue()[:end]
            self.assertLess(len(prefix), len(image.getvalue()))
            self.assertEqual(image_header_size(prefix), (101, 67))

    def test_local_upstream_addresses_rejected(self):
        with patch("feeds.socket.getaddrinfo", return_value=[
            (None, None, None, "", ("127.0.0.1", 80)), (None, None, None, "", ("10.0.0.1", 80)),
            (None, None, None, "", ("ff02::1", 80)), (None, None, None, "", ("::ffff:127.0.0.1", 80))
        ]):
            with self.assertRaises(ValueError):
                public_connections("forbidden.example.test", 80)

        with patch("feeds.socket.getaddrinfo", return_value=[(None, None, None, "", ("1.1.1.1", 80))]):
            self.assertEqual(public_connections("public.example.test", 80), ["1.1.1.1"])

    def test_compatibility_cursor_and_brief_article(self):
        namespace = {"mp": "urn:mypaper:rss:1"}
        path = f"/rss/{FEED_KEY}/all.xml"
        first = ET.fromstring(self.client.get(path + "?limit=1&brief=1").data)
        first_id = first.findtext("./channel/item/guid")
        cursor = first.findtext("./channel/mp:nextCursor", namespaces=namespace)
        self.assertEqual(first.findtext("./channel/mp:brief", namespaces=namespace), "1")
        self.assertEqual(first.findtext("./channel/item/source"), self.config["sources"][0]["name"])
        self.assertIsNone(first.findtext("./channel/item/description"))
        second = ET.fromstring(self.client.get(path + "?brief=1&limit=1&cursor=" + cursor).data)
        self.assertEqual(second.findtext("./channel/item/title"), "Two")
        self.assertIsNone(second.findtext("./channel/mp:nextCursor", namespaces=namespace))
        detail = ET.fromstring(self.client.get(path + "?article=" + first_id).data)
        self.assertIn("Hello <strong>world</strong>", detail.findtext("./channel/item/description"))
        self.assertEqual(detail.find("./channel/item/source").get("url"), self.config["sources"][0]["url"])
        self.assertEqual(self.client.get(path + "?cursor=invalid").status_code, 400)
        self.assertEqual(self.client.get(
            f"/rss/{FEED_KEY}/source-sspai.xml?article=" + first_id).status_code, 404)

    def test_formatting_and_images_survive_rss_detail(self):
        content, body, images = normalized_content(
            """<h2>Heading</h2><p align="right" onmouseover="bad()">A <strong>bold <em>italic</em></strong>.
            <img src="/photo.jpg?v=1&amp;n=2" width="640" height="320">
            <span style="font-size:125%;font-weight:600;font-style:italic;color:red;
                         background:url(https://example.org/pixel)">Larger text</span></p>
            <script>bad()</script><p>1 &lt; 2</p>""", ARTICLE_URL)
        self.assertIn("<h2>Heading</h2>", content)
        self.assertIn('<p style="text-align:right">', content)
        self.assertIn("<strong>bold <em>italic</em></strong>", content)
        self.assertIn('style="font-size:125%;font-weight:600;font-style:italic"', content)
        self.assertIn("1 &lt; 2", content)
        for unsafe in ("bad()", "onmouseover", "background", "color:red"):
            self.assertNotIn(unsafe, content)
        self.assertEqual(images, ["https://www.ithome.com/photo.jpg?v=1&n=2"])
        self.assertLess(content.index("<img"), content.index("Larger text"))
        self.assertEqual(body, "Heading\nA bold italic. Larger text\n1 < 2")
        item = self.api("items?source=ithome").json["items"][0]
        xml = self.client.get(f"/rss/{FEED_KEY}/source-ithome.xml?article={item['id']}&format=gray4")
        description = ET.fromstring(xml.data).findtext("./channel/item/description")
        self.assertIn("<strong>world</strong>", description)
        self.assertIn(".gray4", description)

    def test_feed_encoding_upgrade_refetches_and_relays_chinese_title(self):
        source = self.config["sources"][0]
        title = "韩国年度出口额首破万亿美元，三星、SK 海力士高管获最高产业界勋章"
        feed = RSS.decode("utf-8").replace("<title>One</title>", f"<title>{title}</title>")
        with database(self.path) as conn:
            conn.execute("UPDATE articles SET title='legacy corrupted title' WHERE source='ithome'")
            conn.execute("UPDATE source_status SET etag='old', last_modified='old' WHERE source='ithome'")
            conn.execute("PRAGMA user_version=2")

        initialize(self.path)

        for encoding, content_type in (("utf-8", "text/xml"), ("gb18030", "text/xml; charset=gb18030")):
            with self.subTest(encoding=encoding):
                with patch("feeds.fetch", return_value=(
                    200, {"Content-Type": content_type}, feed.encode(encoding), source["url"]
                )) as fetch:
                    count = refresh_source(self.path, source, self.config["categories"], verify=True)
                self.assertEqual(count, 1)
                self.assertEqual(fetch.call_args.args[2], {})
                item = self.api("items?source=ithome").json["items"][0]
                self.assertEqual(item["title"], title)
                rss = f"/rss/{FEED_KEY}/source-ithome.xml"
                for query in ("brief=1", f"article={item['id']}"):
                    response = self.client.get(f"{rss}?{query}")
                    self.assertEqual(ET.fromstring(response.data).findtext("./channel/item/title"), title)

    def test_cached_extraction_restores_inline_styles_after_upgrade(self):
        source = self.config["sources"][0]
        with database(self.path) as conn:
            conn.execute("UPDATE articles SET body='Hello world continued', extracted=1, "
                         "content_style_version=0 WHERE source='ithome'")
            conn.execute("UPDATE source_status SET etag='old' WHERE source='ithome'")
            conn.execute("PRAGMA user_version=1")
        initialize(self.path)
        markup = b'<html><body><article><p style="text-align:center">Hello <em>world</em> continued</p></article></body></html>'
        with patch("feeds.fetch", side_effect=[
            (200, {"ETag": "new"}, RSS, source["url"]),
            (200, {"Content-Type": "text/html"}, markup, ARTICLE_URL),
        ]) as fetch:
            refresh_source(self.path, source, self.config["categories"])
        self.assertEqual(fetch.call_args_list[0].args[2], {})
        item = self.api("items?source=ithome").json["items"][0]
        content = self.api("items/" + item["id"]).json["body_html"]
        self.assertIn('style="text-align:center"', content)
        self.assertIn("<em>world</em>", content)

    def test_rss_size_is_bounded_and_complete(self):
        with database(self.path) as conn:
            for index in range(2, 17):
                conn.execute("INSERT INTO articles VALUES (?,?,?,?,?,?,?,?,?,?,?,0)",
                             (f"{index:032x}", "ithome", "technology", "Large", ARTICLE_URL,
                              1, "文" * 24000, "文" * 24000, "[]", 0, 0))
        response = self.client.get(f"/rss/{FEED_KEY}/all.xml?limit=20")
        self.assertLessEqual(len(response.data), 240 * 1024)
        items = ET.fromstring(response.data).findall("./channel/item")
        self.assertGreater(len(items), 2)
        self.assertLess(len(items), 16)
        cursor = ET.fromstring(response.data).findtext("./channel/{urn:mypaper:rss:1}nextCursor")
        second = ET.fromstring(self.client.get(f"/rss/{FEED_KEY}/all.xml?limit=20&cursor={cursor}").data)
        first_ids = {i.findtext("guid") for i in items}
        self.assertTrue(second.findall("./channel/item"))
        self.assertTrue(first_ids.isdisjoint(i.findtext("guid") for i in second.findall("./channel/item")))


if __name__ == "__main__":
    unittest.main()
