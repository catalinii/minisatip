/*
 * Copyright (C) 2014-2020 Catalin Toda <catalinii@yahoo.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307
 * USA
 *
 */
#include "opts.h"
#include "utils.h"
#include "utils/fifo.h"
#include "utils/testing.h"
#include <atomic>
#include <fstream>
#include <ranges>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

int test_mkdir_recursive() {
    const char *dir = "/tmp/minisatip/test";
    mkdir_recursive(dir);

    struct stat sb;
    ASSERT(stat(dir, &sb) == 0 && S_ISDIR(sb.st_mode),
           "stat should report that directory exists");

    return 0;
}

int test_fifo() {
    SFIFO f;
    char buf[] = {0, 1, 2, 3, 4, 5};
    memset(&f, 0, sizeof(f));
    create_fifo(&f, 10);

    ASSERT(0 == fifo_pop(&f, buf, sizeof(buf)),
           "Expected 0 bytes to be popped from the fifo");

    // test force writing
    ASSERT(sizeof(buf) == fifo_push(&f, buf, sizeof(buf)),
           "Failed to write record");
    ASSERT(sizeof(buf) == fifo_push_force(&f, buf, sizeof(buf), 1),
           "Failed to write record with force");

    free_fifo(&f);

    // pushing more bytes than available fails without force
    SFIFO f2;
    char buf2[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    char buf3[4] = {8, 9, 10, 11};
    memset(&f2, 0, sizeof(f2));
    create_fifo(&f2, 10);
    ASSERT(sizeof(buf2) == fifo_push(&f2, buf2, sizeof(buf2)),
           "Failed to fill fifo");
    ASSERT(0 == fifo_push(&f2, buf3, sizeof(buf3)),
           "Expected push beyond available space to fail");
    ASSERT(sizeof(buf3) == fifo_push_force(&f2, buf3, sizeof(buf3), 1),
           "Failed to force write beyond available space");

    free_fifo(&f2);

    // Test fifo_pop_offset available calculation when read_index is 0 but
    // offset is non-zero
    SFIFO f3;
    memset(&f3, 0, sizeof(f3));
    create_fifo(&f3, 100);
    char in_buf[50] = {0};
    fifo_push_force(&f3, in_buf, 50, 1); // write_index = 50, read_index = 0
    uint64_t offset = 30;                // 20 bytes available at offset 30
    char out_buf[50] = {0};
    size_t popped = fifo_pop_offset(&f3, out_buf, 50, &offset);
    ASSERT_EQUAL(
        popped, 20,
        "Expected fifo_pop_offset to cap to write_index - offset (20 bytes)");
    ASSERT_EQUAL(offset, 50, "Expected offset to advance to write_index (50)");
    free_fifo(&f3);

    return 0;
}

int test_frame_types() {
    using namespace std::string_view_literals;
    constexpr auto empty = "RTSP/1.0 200 OK\r\n\r\n"sv;
    constexpr auto header = "RTSP/1.0 200 OK\r\nContent-Length: 23\r\n\r\n"sv;
    constexpr auto full = "RTSP/1.0 200 OK\r\nContent-Length: 4\r\n\r\ntest"sv;
    constexpr auto request =
        "OPTIONS rtsp://1.2.3.4 RTSP/1.0\r\nContent-Length: 2\r\n\r\nbu"sv;
    constexpr auto response = FrameType::RtspResponse;
    ASSERT_EQUAL(rtsp_http_frame_size(empty, 256, response), empty.size(),
                 "response without a body");
    ASSERT_EQUAL(rtsp_http_frame_size(header, 256, response), 0,
                 "response still missing its body");
    ASSERT_EQUAL(rtsp_http_frame_size(full, 256, response), full.size(),
                 "response with its body");
    ASSERT_EQUAL(
        rtsp_http_frame_size(full.substr(0, full.size() - 1), 256, response), 0,
        "the last body byte is outside the supplied length");
    ASSERT_EQUAL(
        rtsp_http_frame_size(request, 256, FrameType::RtspOrHttpRequest),
        request.size(), "request with its body");
    ASSERT_EQUAL(rtsp_http_frame_size(request, 256, FrameType::HttpRequest), -1,
                 "RTSP method on the HTTP listener");
    return 0;
}

int test_rtsp_http_frame_size() {
    using namespace std::string_view_literals;
    constexpr auto frame = "RTSP/1.0 200 OK\r\nX-Content-Length: 8\r\n"
                           "Content-Length:\t4 \t\r\n\r\ntest"sv;
    constexpr int capacity = static_cast<int>(frame.size());
    for (size_t n = 0; n < frame.size(); ++n) {
        ASSERT_EQUAL(rtsp_http_frame_size(frame.substr(0, n), capacity,
                                          FrameType::RtspResponse),
                     0, "wait for the complete header and body");
    }
    ASSERT_EQUAL(rtsp_http_frame_size(frame, capacity, FrameType::RtspResponse),
                 capacity, "a frame may fill the buffer exactly");
    ASSERT_EQUAL(rtsp_http_frame_size(frame.substr(0, frame.size() - 4),
                                      capacity - 1, FrameType::RtspResponse),
                 -1, "the header counts against the body budget");
    ASSERT_EQUAL(
        rtsp_http_frame_size(frame.substr(0, 16), 16, FrameType::RtspResponse),
        -1, "a full buffer cannot hold the rest of the header");

    constexpr auto duplicate = "RTSP/1.0 200 OK\r\nContent-Length: 0\r\n"
                               "content-length: 0\r\n\r\n"sv;
    ASSERT_EQUAL(rtsp_http_frame_size(duplicate, 256, FrameType::RtspResponse),
                 -1, "a repeated length is invalid even if the values agree");
    constexpr auto bad_header = "RTSP/1.0 200 OK\r\nX-Test: a\0b\r\n\r\n"sv;
    ASSERT_EQUAL(rtsp_http_frame_size(bad_header, 256, FrameType::RtspResponse),
                 -1, "a NUL must not truncate the header for the reply parser");
    char request[] = "POST / HTTP/1.1\r\nContent-Length: 17\r\n\r\n"
                     "Content-Length: 8";
    ASSERT_EQUAL(rtsp_http_frame_size(request, 256, FrameType::HttpRequest),
                 sizeof(request) - 1, "header-like text in the body is data");
    char malformed[] = "POST / HTTP/1.1\r\nContent-Length: +0\r\n\r\n";
    ASSERT_EQUAL(rtsp_http_frame_size(malformed, 256, FrameType::HttpRequest),
                 -1, "an invalid size must fail request validation");
    return 0;
}

int test_split() {
    auto res1 = split("a,b,c", ',');
    ASSERT_EQUAL(res1.size(), 3, "Expected 3 elements");
    ASSERT(res1[0] == "a", "Expected 'a'");
    ASSERT(res1[1] == "b", "Expected 'b'");
    ASSERT(res1[2] == "c", "Expected 'c'");

    auto res2 = split("  a , b \n, c\r", ',');
    ASSERT_EQUAL(res2.size(), 3,
                 "Expected 3 elements after filtering control characters");
    ASSERT(res2[0] == "a", "Expected 'a'");
    ASSERT(res2[1] == "b", "Expected 'b'");
    ASSERT(res2[2] == "c", "Expected 'c'");

    auto res3 = split("a,,b", ',');
    ASSERT_EQUAL(res3.size(), 2, "Expected 2 elements, empty elements ignored");
    ASSERT(res3[0] == "a", "Expected 'a'");
    ASSERT(res3[1] == "b", "Expected 'b'");

    return 0;
}

int test_strip() {
    ASSERT(strip("  hello") == "hello", "Expected leading spaces stripped");
    ASSERT(strip("world  ") == "world  ",
           "Expected trailing spaces not stripped");
    ASSERT(strip("   ") == "", "Expected empty string view for all spaces");
    ASSERT(strip("") == "", "Expected empty string view for empty input");
    return 0;
}

int test_parse_int_and_enum_map() {
    ASSERT_EQUAL(parse_int("123"), 123, "Expected 123");
    ASSERT_EQUAL(parse_int("  -456"), -456, "Expected -456");
    ASSERT_EQUAL(parse_int("+789"), 789, "Expected 789");
    ASSERT_EQUAL(parse_int("invalid", 42), 42, "Expected 42 for invalid int");

    enum class TestEnum { ZERO, ONE, TWO };

    EnumMap<TestEnum> my_map({{"zero", TestEnum::ZERO},
                              {"one", TestEnum::ONE},
                              {"two", TestEnum::TWO}});

    ASSERT(my_map.lookup("one").value_or(TestEnum::ZERO) == TestEnum::ONE,
           "Expected ONE");
    ASSERT(my_map.lookup("TWO").value_or(TestEnum::ZERO) == TestEnum::TWO,
           "Expected TWO");
    ASSERT(!my_map.lookup("three").has_value(),
           "Expected nullopt for invalid key");

    return 0;
}

int test_check_strs() {
    const char *const map[] = {"zero", "one", "two", nullptr};
    ASSERT_EQUAL(check_strs("one", map, -1), 1, "Expected index 1");
    ASSERT_EQUAL(check_strs("two", map, -1), 2, "Expected index 2");
    ASSERT_EQUAL(check_strs("invalid", map, -1), -1, "Expected default -1");
    return 0;
}

int test_header_parameter() {
    std::vector<std::string_view> args1 = {"Session:", "12345"};
    ASSERT(header_parameter(args1, 0) == "12345", "Expected '12345'");

    std::vector<std::string_view> args2 = {"Session:54321"};
    ASSERT(header_parameter(args2, 0) == "54321", "Expected '54321'");

    std::vector<std::string_view> args3 = {"Session", ":", "abcde"};
    ASSERT(header_parameter(args3, 0) == "abcde", "Expected 'abcde'");

    return 0;
}

int test_readfile_content_type() {
    // readfile must report image/x-icon for .ico (favicon) and keep
    // the existing mappings for the other extensions
    const char *dir = "/tmp/minisatip/test-ctype";
    mkdir_recursive(dir);
    const char *names[] = {"a.ico", "b.png", "c.jpg", "d.html", "e.bin"};
    for (const char *n : names) {
        std::ofstream f(std::string(dir) + "/" + n);
        ASSERT(f.is_open(), "could not create fixture file");
        f << 'x';
    }
    const char *saved = opts.document_root;
    opts.document_root = dir;
    struct Case {
        const char *fn;
        const char *mime;
    };
    const Case cases[] = {
        {"/a.ico", "image/x-icon"},
        {"/b.png", "image/png"},
        {"/c.jpg", "image/jpeg"},
        {"/d.html", "text/html"},
        {"/e.bin", "application/octet-stream"},
    };
    for (const auto &c : cases) {
        char ctype[500];
        int len = 0;
        char *mem = readfile(c.fn, ctype, &len);
        ASSERT(mem != nullptr, "readfile should open fixture file");
        ASSERT(strstr(ctype, c.mime) != nullptr,
               "readfile reported wrong Content-Type");
        closefile(mem, len);
    }
    opts.document_root = saved;
    return 0;
}

struct TestSlot {
    std::atomic<bool> enabled{false};
    std::atomic<bool> allocated{false};
    int id{-1};
};

struct TestBothSlot {
    std::atomic<bool> enabled{false};
    std::atomic<bool> allocated{false};
    int id{-1};
    int sid{-1};
};

int test_obtain() {
    SegmentedPool<TestSlot *, 1> pool; // one bucket holds 64 slots
    TestSlot *s0 = pool.obtain();
    ASSERT(s0 && s0->id == 0, "first slot gets id 0");
    ASSERT(s0->allocated && !s0->enabled,
           "claimed slot is allocated but not enabled");
    s0->enabled = true;
    TestSlot *s1 = pool.obtain();
    ASSERT(s1 && s1->id == 1, "second slot gets id 1");
    s1->enabled = true;
    ASSERT(pool.obtain()->id == 2, "third slot gets id 2");
    TestSlot *s2 = pool[2];
    s2->enabled = true;
    for (int i = 3; i < 64; ++i) {
        TestSlot *s = pool.obtain();
        ASSERT(s && s->id == i, "slot id matches claim order");
        s->enabled = true;
    }
    ASSERT(pool.obtain() == nullptr, "full pool returns nullptr");
    s1->enabled = false;
    s1->allocated = false;
    TestSlot *reuse = pool.obtain();
    ASSERT(reuse && reuse->id == 1, "freed slot is reused");
    ASSERT(reuse == pool[1], "reuse returns the same object");

    SegmentedPool<TestBothSlot *, 1> bpool;
    TestBothSlot *bs0 = bpool.obtain();
    ASSERT(bs0 && bs0->id == 0 && bs0->sid == -1,
           "type with both fields gets id, sid untouched");
    return 0;
}

int test_obtain_mt() {
    constexpr int N = 64, T = 8;
    SegmentedPool<TestSlot *, 1> pool;
    std::atomic<int> total{0};
    auto worker = [&]() {
        int n = 0;
        while (TestSlot *s = pool.obtain()) {
            s->enabled = true;
            n++;
        }
        total += n;
    };
    std::vector<std::thread> th;
    for (int t = 0; t < T; t++)
        th.emplace_back(worker);
    for (auto &t : th)
        t.join();
    ASSERT(total == N, "all slots claimed exactly once");
    // The loop index is the expected id here.
    for (int i : std::views::iota(0, N)) {
        TestSlot *s = pool[static_cast<size_t>(i)];
        ASSERT(s && s->id == i, "slot id matches index");
    }
    ASSERT(pool.obtain() == nullptr, "full stays full");
    return 0;
}

int test_obtain_churn() {
    constexpr int N = 64, T = 8, K = 10000;
    SegmentedPool<TestSlot *, 1> pool;
    std::array<std::atomic<bool>, N> held{};
    std::atomic<int> dups{0}, bad_id{0}, total{0};
    auto worker = [&]() {
        for (int k = 0; k < K; k++) {
            TestSlot *s = nullptr;
            while (!(s = pool.obtain()))
                std::this_thread::yield();
            int id = s->id;
            if (id < 0 || id >= N)
                bad_id++;
            else if (held[static_cast<size_t>(id)].exchange(true))
                dups++;
            s->enabled = true;
            s->enabled = false;
            // Drop the hold before publishing the release, so a racing
            // claimer never sees a stale hold.
            if (id >= 0 && id < N)
                held[static_cast<size_t>(id)] = false;
            s->allocated = false;
            total++;
        }
    };
    std::vector<std::thread> th;
    for (int t = 0; t < T; t++)
        th.emplace_back(worker);
    for (auto &t : th)
        t.join();
    ASSERT(dups == 0, "no slot claimed twice at once");
    ASSERT(bad_id == 0, "claimed ids stay in range");
    ASSERT(total == T * K, "all iterations claimed a slot");
    return 0;
}

int main() {
    opts.log = 255;
    strcpy(thread_info[thread_index].thread_name, "test_utils");
    TEST_FUNC(test_obtain(), "testing obtain");
    TEST_FUNC(test_obtain_mt(), "testing obtain mt");
    TEST_FUNC(test_obtain_churn(), "testing obtain churn");
    TEST_FUNC(test_mkdir_recursive(), "testing directory creation");
    TEST_FUNC(test_readfile_content_type(), "testing readfile content types");
    TEST_FUNC(test_fifo(), "testing fifo");
    TEST_FUNC(test_frame_types(), "testing request and response types");
    TEST_FUNC(test_rtsp_http_frame_size(), "testing RTSP and HTTP framing");
    TEST_FUNC(test_split(), "testing split");
    TEST_FUNC(test_strip(), "testing strip");
    TEST_FUNC(test_parse_int_and_enum_map(), "testing parse_int and EnumMap");
    TEST_FUNC(test_check_strs(), "testing check_strs");
    TEST_FUNC(test_header_parameter(), "testing header_parameter");
    return 0;
}
