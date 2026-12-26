// Host regression for FB2 multi-paragraph <title> conversion.
// Compile with main/parser/fb2_parser.cpp and main/parser/epub_html.cpp,
// -I main -I tools/tests/docx_stubs. ZIP transport is mocked; this test opens
// plain .fb2 files only.
#include "parser/epub_zip.h"
#include "parser/fb2_parser.h"
#include "parser/epub_html.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace app_paths {
const char *fb2_cache_dir() { return "."; }
void ensure_dir(const char *) {}
}

bool EpubZip::open(const char *) { return false; }
void EpubZip::close() { _path.clear(); }
bool EpubZip::entry_info(const std::string &, Entry *) const { return false; }
std::vector<std::string> EpubZip::entry_names() const { return {}; }
bool EpubZip::extract_entry_to_file(const std::string &, const std::string &, uint32_t) { return false; }

static std::vector<EpubContentBlock> blocks_for(Fb2Book &book, int index)
{
    std::string html;
    assert(book.read_section_to_string(book.section_item(index).href, &html));
    std::vector<EpubContentBlock> blocks;
    assert(epub_parse_xhtml_blocks(html, book.section_item(index).href, &blocks));
    return blocks;
}

int main()
{
    const auto path = std::filesystem::temp_directory_path() / "fb2_title_host_test.fb2";
    {
        std::ofstream file(path, std::ios::binary);
        file <<
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<FictionBook xmlns=\"http://www.gribuser.ru/xml/fictionbook/2.0\">\n"
            "<body>\n"
            "<section>\n"
            "<title>\n"
            "    <p>ТАЙНА</p>\n"
            "    <p>СТАРОГО ДОМА</p>\n"
            "    <p id=\"sub\">Записки доктора Ватсона</p>\n"
            "</title>\n"
            "<p>Второй тестовый раздел...</p>\n"
            "</section>\n"
            "<section>\n"
            "<p>Перед заголовком</p>\n"
            "<title><p>Глава</p><p>Вторая строка</p></title>\n"
            "<p>Текст после заголовка</p>\n"
            "</section>\n"
            "</body>\n"
            "</FictionBook>\n";
    }

    Fb2Book book;
    assert(book.open(path.string().c_str()));
    assert(book.section_count() == 2);

    std::string section_html;
    assert(book.read_section_to_string(book.section_item(0).href, &section_html));
    const size_t title_begin = section_html.find("<h2");
    const size_t title_end = section_html.find("</h2>", title_begin);
    assert(title_begin != std::string::npos && title_end != std::string::npos);
    const std::string title_html = section_html.substr(title_begin, title_end - title_begin);
    assert(title_html.find("<p") == std::string::npos);
    assert(title_html.find("<br/>") != std::string::npos);
    assert(title_html.find("<span id=\"sub\"></span>") != std::string::npos);

    auto first = blocks_for(book, 0);
    assert(first.size() == 2);
    assert(first[0].heading && first[0].heading_level == 2);
    assert(!first[0].page_break_before);
    assert(first[0].text == "ТАЙНА\nСТАРОГО ДОМА\nЗаписки доктора Ватсона");
    assert(!first[1].heading && first[1].text == "Второй тестовый раздел...");

    auto second = blocks_for(book, 1);
    assert(second.size() == 3);
    assert(!second[0].heading && second[0].text == "Перед заголовком");
    assert(second[1].heading && second[1].heading_level == 2);
    assert(second[1].page_break_before);
    assert(second[1].text == "Глава\nВторая строка");
    assert(!second[2].heading && second[2].text == "Текст после заголовка");

    book.close();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::puts("FB2 multi-paragraph title PASS: one heading block with hard line breaks");
    return 0;
}
