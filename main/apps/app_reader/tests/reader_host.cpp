/* 主机测试单独编译；传入临时目录中可覆盖的测试文件路径。 */
extern "C" {
#include "../reader_text.h"
}
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static unsigned columns(uint32_t cp) { return cp < 128 ? 1 : 2; }
static const reader_layout_t screen = {36, 8, columns};

static std::string without_newlines(const std::string &s)
{
    std::string result;
    for (char c : s) if (c != '\n') result += c;
    return result;
}

static bool cancel_after_two_reads(void *ctx)
{
    return ++*static_cast<int *>(ctx) == 4;
}

static FILE *fixture(const char *path, const std::string &s)
{
    FILE *f = fopen(path, "w+b");
    assert(f && fwrite(s.data(), 1, s.size(), f) == s.size());
    return f;
}

static void small_files(const char *path)
{
    reader_layout_t wide = {10000, 20, columns};
    const std::string bad = "\xef\xbf\xbd";
    const std::string cjk = "\xe8\xaf\xbb";
    const std::string emoji = "\xf0\x9f\x93\x96";
    const std::string illegal("\xed\xa0\x80\xc0\xaf\xf4\x90\x80\x80", 9);
    const std::string input = "\xef\xbb\xbf" + cjk + "\r\n\ra\tb" + emoji +
                              std::string("\0\x80\xe4", 3) + illegal;
    FILE *f = fixture(path, input);
    reader_block_t block;
    reader_page_t page;
    assert(reader_read_block(f, (uint32_t)input.size(), 0, &block, nullptr, nullptr));
    reader_find_page(&block, 0, &wide, &page);
    std::string expect = cjk + "\n\na b" + emoji;
    for (int i = 0; i < 12; ++i) expect += bad;
    assert(page.text == expect && page.next == input.size());
    assert(!reader_read_block(f, (uint32_t)input.size() + 10, 0, &block, nullptr, nullptr));
    fclose(f);

    f = fixture(path, "");
    assert(reader_read_block(f, 0, 0, &block, nullptr, nullptr));
    reader_find_page(&block, 0, &screen, &page);
    assert(!page.text[0] && page.next == 0);
    fclose(f);

    for (const std::string &token : {std::string("\r\n"), cjk, emoji}) {
        for (size_t split = 1; split < token.size(); ++split) {
            std::string prefix(READER_BLOCK_BYTES - split, 'x');
            std::string bytes = prefix + token + "end";
            f = fixture(path, bytes);
            assert(reader_read_block(f, (uint32_t)bytes.size(), 0, &block, nullptr, nullptr));
            assert(block.end == prefix.size() + token.size());
            reader_find_page(&block, UINT32_MAX, &wide, &page);
            assert(std::string(page.text) == prefix.substr(page.start) + (token == "\r\n" ? "\n" : token));
            assert(reader_read_block(f, (uint32_t)bytes.size(), 1, &block, nullptr, nullptr));
            assert(block.first == page.next);
            reader_find_page(&block, block.first, &wide, &page);
            assert(std::string(page.text) == "end");
            fclose(f);
        }
    }
}

static void bookmarks()
{
    const char *a = "/sdcard/a/book.txt", *b = "/sdcard/b/book.txt";
    assert(reader_tf_path(a) && reader_tf_path("/sdcard/a & b/t.txt"));
    for (const char *p : {"/internal/a", "/sdcardx/a", "/sdcard/", "/sdcard/a/",
                          "/sdcard/../a", "/sdcard/a/./b", "/sdcard//b", "/sdcard/a\\b"})
        assert(!reader_tf_path(p));
    reader_bookmark_t mark = {};
    strcpy(mark.path, a);
    mark.position = 90;
    mark.size = 100;
    mark.modified = 17;
    char ka[10], kb[10];
    reader_bookmark_key(a, ka);
    reader_bookmark_key(b, kb);
    assert(strcmp(ka, kb) != 0 && strlen(ka) == 9);
    assert(reader_bookmark_matches(&mark, a, 100, 17));
    assert(!reader_bookmark_matches(&mark, b, 100, 17));
    assert(!reader_bookmark_matches(&mark, a, 101, 17));
    assert(!reader_bookmark_matches(&mark, a, 100, 18));
    mark.position = 100;
    assert(!reader_bookmark_matches(&mark, a, 100, 17));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *path = argv[1];
    small_files(path);
    bookmarks();

    const uint32_t size = 10 * 1024 * 1024;
    std::string unit = "Reader 42 \xc3\xa9\xe8\xaf\xbb\xf0\x9f\x93\x96\r\n";
    std::string input;
    input.reserve(size);
    while (input.size() + unit.size() <= size) input += unit;
    input.resize(size, 'z');
    FILE *f = fixture(path, input);
    reader_block_t block;
    reader_page_t page;
    int calls = 0;
    assert(!reader_read_block(f, size, 0, &block, cancel_after_two_reads, &calls));
    assert(calls == 4 && ftell(f) == 512);

    std::vector<uint32_t> pages;
    uint32_t next = 0;
    for (uint32_t index = 0; next < size; ++index) {
        assert(reader_read_block(f, size, index, &block, nullptr, nullptr));
        assert(block.first == next);
        while (next < block.end) {
            reader_find_page(&block, next, &screen, &page);
            assert(page.start == next && page.next > next && page.next <= block.end);
            assert(page.next == size || ((unsigned char)input[page.next] & 0xc0) != 0x80);
            std::string expect;
            for (uint32_t i = next; i < page.next; ++i)
                if (input[i] != '\r' && input[i] != '\n') expect += input[i];
            assert(without_newlines(page.text) == expect);
            pages.push_back(next);
            next = page.next;
        }
    }
    assert(next == size);
    uint32_t loaded = UINT32_MAX;
    for (size_t i = pages.size(); i > 0; --i) {
        uint32_t index = pages[i - 1] / READER_BLOCK_BYTES;
        bool switched = loaded != index;
        if (switched) {
            assert(reader_read_block(f, size, index, &block, nullptr, nullptr));
            loaded = index;
        }
        reader_find_page(&block, switched ? UINT32_MAX : next - 1, &screen, &page);
        assert(page.start == pages[i - 1] && page.next == next);
        next = page.start;
    }
    assert(next == 0);
    uint32_t saved = pages[pages.size() - 5];
    assert(reader_read_block(f, size, saved / READER_BLOCK_BYTES, &block, nullptr, nullptr));
    reader_find_page(&block, saved, &screen, &page);
    assert(page.start == saved);
    fclose(f);
    std::printf("%u bytes, %zu pages forward and backward, bookmark at %u; "
                "read window %zu bytes, page buffer %zu bytes\n",
                size, pages.size(), saved, sizeof(block.bytes), sizeof(page.text));
}
