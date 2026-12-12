#include "base/test.hpp"
#include "base/xml.hpp"
#include "engine/rss.hpp"

using namespace mn;
using namespace mn::engine;

TEST(xml_basics) {
    auto r = parse_xml("<?xml version='1.0'?><!-- c --><a x=\"1 &amp; 2\"><b>t&lt;1&#x41;</b><c><![CDATA[<raw>]]></c><d/></a>");
    REQUIRE(r);
    CHECK_EQ(*r->attr("x"), std::string("1 & 2"));
    CHECK_EQ(r->child_text("b"), std::string("t<1A"));
    CHECK_EQ(r->child_text("c"), std::string("<raw>"));
    CHECK(r->child("d") != nullptr);
    CHECK(!parse_xml("not xml"));
}

TEST(rss2_and_torznab) {
    const char* xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:torznab="http://torznab.com/schemas/2015/feed">
<channel><title>Shows</title>
<item><title>The.Show.S02E03.1080p.WEB.h264</title>
  <link>https://example.org/dl/1.torrent</link><guid>abc</guid>
  <pubDate>Tue, 10 Jun 2003 04:00:00 GMT</pubDate>
  <enclosure url="https://example.org/dl/1.torrent" length="1234" type="application/x-bittorrent"/>
  <torznab:attr name="seeders" value="42"/><torznab:attr name="infohash" value="08ADA5A7A6183AAE1E09D831DF6748D566095A10"/>
</item>
<item><title>The.Show.S02E03.720p.HDTV</title><link>magnet:?xt=urn:btih:08ada5a7a6183aae1e09d831df6748d566095a10</link></item>
</channel></rss>)";
    auto f = parse_feed(xml);
    REQUIRE(f);
    CHECK_EQ(f->title, std::string("Shows"));
    REQUIRE(f->items.size() == 2);
    CHECK_EQ(f->items[0].seeders, 42);
    CHECK_EQ(f->items[0].size, u64(1234));
    CHECK_EQ(f->items[0].pub_date, i64(1055217600));
    CHECK_EQ(f->items[0].info_hash, std::string("08ada5a7a6183aae1e09d831df6748d566095a10"));
    CHECK_EQ(f->items[1].info_hash, std::string("08ada5a7a6183aae1e09d831df6748d566095a10"));
}

TEST(atom_feed) {
    auto f = parse_feed(R"(<feed xmlns="http://www.w3.org/2005/Atom"><title>A</title>
      <entry><title>X</title><id>urn:1</id><updated>2024-01-02T03:04:05Z</updated>
      <link rel="alternate" href="https://x/page"/><link rel="enclosure" type="application/x-bittorrent" href="https://x/a.torrent"/></entry></feed>)");
    REQUIRE(f);
    REQUIRE(f->items.size() == 1);
    CHECK_EQ(f->items[0].link, std::string("https://x/a.torrent"));
    CHECK_EQ(f->items[0].pub_date, i64(1704164645));
}

TEST(episode_parsing_and_rules) {
    auto e = parse_episode("Show.Name.S03E07.PROPER.1080p");
    REQUIRE(e);
    CHECK_EQ(e->season, 3);
    CHECK_EQ(e->episode, 7);
    CHECK(e->proper);
    e = parse_episode("show 2x11 hdtv");
    REQUIRE(e);
    CHECK_EQ(e->episode, 11);
    e = parse_episode("Show S04 Complete 1080p");
    REQUIRE(e);
    CHECK_EQ(e->episode, -1);

    RssRule r;
    r.must_contain = "the.show 1080p|2160p";
    r.must_not_contain = "cam";
    r.episode_filter = "2x03-;3x";
    FeedItem a{"The.Show.S02E03.1080p.WEB", "u1", "g1"};
    FeedItem b{"The.Show.S02E03.2160p.WEB", "u2", "g2"};
    FeedItem c{"The.Show.S02E02.1080p.WEB", "u3", "g3"};
    FeedItem d{"The.Show.S02E04.720p", "u4", "g4"};
    FeedItem p{"The.Show.S02E03.REPACK.1080p", "u5", "g5"};
    CHECK(r.matches(a, "feed"));
    r.mark_downloaded(a);
    CHECK(!r.matches(b, "feed"));   // same episode, smart filter
    CHECK(r.matches(p, "feed"));    // proper/repack allowed once
    CHECK(!r.matches(c, "feed"));   // before 2x03
    CHECK(!r.matches(d, "feed"));   // 720p
    auto j = r.to_json();
    auto back = RssRule::from_json(j);
    CHECK(!back.matches(b, "feed"));
}
