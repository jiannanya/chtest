#include "runner_test_support.hpp"
#include <future>

namespace {
using namespace verification;
struct BadFormatter {};
std::ostream& operator<<(std::ostream& stream, BadFormatter) {
    stream.setstate(std::ios::badbit);
    return stream;
}
void formatting_errors() {
    reset();
    add("bad output formatter", [] { chtest::ts_cout() << "prefix" << BadFormatter{} << "lost"; });
    expect(run() == 1 && chtest::output_failed(), "bad output formatter makes run fail");
    expect(output.find("prefix") != std::string::npos, "failed formatter preserves completed prefix");
    reset();
    add("next run recovers", [] { chtest::ts_cout() << 42; CHECK(true); });
    expect(run() == 0 && !chtest::output_failed(), "subsequent run clears output failure state");
}
void assertion_lines() {
    const auto saved_color = chtest::Color::instance().enabled;
    for (bool color : {false, true}) {
        chtest::Color::instance().set_enabled(color);
        const std::string prefix = color ? "\033[32m    OK  : \033[0m" : "    OK  : ";
        const auto capacity = 256 - prefix.size() - 1; // reserve the newline
        const std::size_t sizes[]{0, 1, capacity - 1, capacity, capacity + 1, 8192};
        for (const auto size : sizes) {
            std::string body(size, 'x');
            if (!body.empty()) body[body.size() / 2] = '\0';
            output.clear();
            chtest::record_check(true, "file", 1, body, {}, false, false);
            expect(output == prefix + body + '\n', "colored and plain assertion lines preserve every byte");
        }
    }
    chtest::Color::instance().set_enabled(saved_color);
}
void macro_lines() {
    for (bool color : {false, true}) {
        reset();
        add("assertion text", [] {
            CHECK(true);
            CHECK_EQ(1, 1);
            CHECK_EQ(1, 2);
        });
        char program[] = "probe", plain[] = "--no-color";
        char* arguments[] = {program, plain};
        expect(chtest::run(color ? 1 : 2, arguments) == 1, "intentional assertion failure is recorded");
        const std::string ok = color ? "\033[32m    OK  : \033[0m" : "    OK  : ";
        const std::string fail = color ? "\033[31m    FAIL: \033[0m" : "    FAIL: ";
        expect(output.find(ok + "true\n" + ok + "1 == 1\n" + fail + "1 == 2\n") != std::string::npos,
               "macro expressions keep their exact bytes in success and failure lines");
        expect(chtest::agg().checks == 3 && chtest::agg().failures == 1, "literal assertions count once");
    }
    reset();
}
void case_lines() {
    reset();
    const auto saved = chtest::Color::instance().enabled;
    for (bool color : {false, true}) {
        chtest::Color::instance().set_enabled(color);
        for (const auto size : {0u, 1u, 241u, 249u, 256u, 8192u}) {
            std::string name(size, 'x');
            if (size) name[size / 2] = '\0';
            const std::string prefix = color ? "\033[34mcase: \033[0m" : "case: ";
            const std::string subcase = color ? "\033[2m  subcase: \033[0m" : "  subcase: ";
            output.clear();
            chtest::print_case_start(name, 0, 1);
            chtest::print_case_start(name, 9, 123);
            chtest::print_subcase_start(name);
            expect(output == prefix + name + '\n' + prefix + name + "  (run 10/123)\n" + subcase + name + '\n',
                   "case headers preserve names, ANSI sequences and repetition numbers");
            chtest::registry().clear();
            add(name, [] { throw std::runtime_error("listed case executed"); });
            expect(run({"--cases"}) == 0 && output == "[cases]\n  " + name + '\n', "case listing preserves name bytes");
            chtest::Color::instance().set_enabled(color);
        }
    }
    chtest::Color::instance().set_enabled(saved);
}
void summary_chunks() {
    reset();
    const bool saved_color = chtest::Color::instance().enabled;
    for (bool color : {false, true}) {
        chtest::Color::instance().enabled = color;
        std::vector<std::string> chunks;
        chtest::set_output_sink([&](std::string_view text) { chunks.emplace_back(text); });
        auto& totals = chtest::agg();
        totals.case_times.push_back({"case A", 1.5});
        totals.subcase_times.push_back({"case A :: child", 0.5});
        totals.slow_case_info.push_back({"case A", 1.5});
        chtest::print_summary(1, 1, 3, 0, 1.5);
        const std::string blue = color ? "\033[34m" : "", green = color ? "\033[32m" : "";
        const std::string yellow = color ? "\033[33m" : "", off = color ? "\033[0m" : "";
        const std::vector<std::string> expected{
            "\n", blue + "[chtest] " + off + "cases=1 subcases=1 checks=3 failures=0 time=1.50ms skipped=0"
            " failed_cases=0 retried_failures=0 timeouts=0 retries=0\n", green + "ALL PASSED\n" + off,
            blue + "[case timings]\n" + off, "  case A : 1.5 ms\n",
            blue + "[subcase timings]\n" + off, "  case A :: child : 0.5 ms\n",
            yellow + "[slow cases] (threshold set)\n" + off, "  case A : 1.5 ms\n"
        };
        expect(chunks == expected, "summary counters, timing rows and ANSI resets preserve sink boundaries");
        reset();
    }
    chtest::Color::instance().enabled = saved_color;
}
void numeric_messages() {
    reset();
    const long long signed_values[] = {0, 1, -1, 7, 42, 1000, 1234567890, -2147483648LL, 2147483647LL,
                                       (-9223372036854775807LL - 1), 9223372036854775807LL};
    std::string expected;
    {
        auto actual = chtest::ts_cout();
        std::ostringstream reference;
        for (const long long value : signed_values) {
            actual << value << ' ';
            reference << value << ' ';
            actual << static_cast<int>(value) << ' ' << static_cast<short>(value) << ' ';
            reference << static_cast<int>(value) << ' ' << static_cast<short>(value) << ' ';
            actual << static_cast<unsigned int>(value) << ' ' << static_cast<unsigned long long>(value) << ' ';
            reference << static_cast<unsigned int>(value) << ' ' << static_cast<unsigned long long>(value) << ' ';
        }
        actual << static_cast<unsigned short>(65535) << ' ' << static_cast<unsigned>(4294967295U) << ' '
               << static_cast<unsigned long long>(18446744073709551615ULL);
        reference << static_cast<unsigned short>(65535) << ' ' << 4294967295U << ' ' << 18446744073709551615ULL;
        expected = reference.str();
    }
    expect(output == expected, "direct integer spelling matches the standard stream byte for byte");
    // A following operand of any other type still switches the whole message to
    // the stream without losing or reordering the digits already spelled.
    reset();
    {
        auto actual = chtest::ts_cout();
        std::ostringstream reference;
        actual << 17 << " mixed " << 3.5 << ' ' << true;
        reference << 17 << " mixed " << 3.5 << ' ' << true;
        expected = reference.str();
    }
    expect(output == expected, "a non-integer operand keeps stream semantics after direct digits");
    // Manipulators still take over the message and keep standard formatting.
    reset();
    {
        auto actual = chtest::ts_cout();
        std::ostringstream reference;
        actual << 42 << std::hex << std::showbase << std::setw(6) << std::setfill('_') << 255;
        reference << 42 << std::hex << std::showbase << std::setw(6) << std::setfill('_') << 255;
        expected = reference.str();
    }
    expect(output == expected, "manipulators after direct digits keep standard formatting");
    reset();
}
void message_growth() {
    reset();
    for (const auto length : {0u, 255u, 256u, 257u, 271u, 272u, 273u, 8192u}) {
        output.clear();
        std::string source(length, 'x');
        if (length) source[length / 2] = '\0';
        std::ostringstream reference;
        {
            auto message = chtest::ts_cout();
            message << std::string_view(source);
            reference << std::string_view(source);
            source.assign(length + 128, 'y');
            for (int i = 0; i < 1024; ++i) { message << 'a'; reference << 'a'; }
            message << std::hex << std::setw(12) << std::setfill('0') << 255 << source << '\0';
            reference << std::hex << std::setw(12) << std::setfill('0') << 255 << source << '\0';
        }
        expect(output == reference.str(), "message growth preserves inserted bytes and subsequent stream state");
    }
}
void random_messages() {
    reset();
    std::mt19937 rng(20260912);
    for (int message = 0; message < 300; ++message) {
        output.clear();
        std::ostringstream reference;
        {
            auto actual = chtest::ts_cout();
            for (int part = 0; part < 24; ++part) {
                const auto size = static_cast<std::size_t>(rng() % 2049);
                const std::string text(size, static_cast<char>(rng() % 128));
                actual << std::string_view(text);
                reference << std::string_view(text);
                if (message % 3 && part == 12) {
                    actual << std::hex << std::showbase << std::setw(8) << std::setfill('_') << message;
                    reference << std::hex << std::showbase << std::setw(8) << std::setfill('_') << message;
                }
                actual << '\0'; reference << '\0';
            }
        }
        expect(output == reference.str(), "growing text and formatted streams match standard byte output");
    }
}
void chunk_boundaries() {
    for (const auto limit : {0u, 1u, 31u, 128u, 1024u}) {
        reset();
        std::string expected;
        {
            chtest::case_output_collector collector(limit);
            chtest::append_output(collector.buf.get(), std::string_view{});
            chtest::append_output(nullptr, std::string_view{});
            for (int i = 0; i < 400; ++i) {
                const auto size = static_cast<std::size_t>(i % 5 == 0 ? limit + 1 : i % 129);
                const std::string text(size, static_cast<char>('a' + i % 26));
                chtest::append_output(collector.buf.get(), text);
                expected += text;
                expect(collector.buf->buf.size() <= limit, "buffer payload respects configured limit");
            }
        }
        expect(output == expected, "small, exact-limit, oversized and empty messages preserve serial order");
    }
}
void concurrent_refill() {
    // Hold a flushing callback while another producer fills the emptied buffer.
    // The pending message must recheck capacity before appending.
    reset();
    std::promise<void> entered, release;
    auto ready = entered.get_future();
    auto released = release.get_future().share();
    std::atomic<bool> first{true};
    chtest::set_output_sink([&](std::string_view text) {
        output.append(text);
        if (first.exchange(false)) { entered.set_value(); released.wait(); }
    });
    auto buffer = std::make_shared<chtest::PerCaseBuffer>();
    buffer->limit = 8;
    chtest::append_output(buffer.get(), "aaaaaa");
    std::thread flusher([&] { chtest::append_output(buffer.get(), "bbb"); });
    const bool started = ready.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    if (started) chtest::append_output(buffer.get(), "cccccc");
    release.set_value();
    flusher.join();
    expect(started, "flush reached sink callback");
    chtest::append_output(buffer.get(), "dddddddd");
    expect(output == "aaaaaaccccccbbbdddddddd", "concurrent refill rechecks capacity without overwriting a producer");
    expect(buffer->buf.empty(), "oversized message drains pending buffered data");
}
void direct_large_messages() {
    reset();
    const std::string large(chtest::direct_message_threshold + 37, 'L');
    auto buffer = std::make_shared<chtest::PerCaseBuffer>();
    buffer->limit = 64; // pending content must be flushed before a direct message
    chtest::append_output(buffer.get(), "pending-");
    chtest::append_output(buffer.get(), large);
    expect(output == "pending-" + large, "a direct message flushes pending chunks first and keeps order");
    expect(buffer->buf.empty(), "a direct message leaves no buffered payload behind");
    chtest::append_output(buffer.get(), large);
    expect(output == "pending-" + large + large, "consecutive direct messages keep their order");
    expect(buffer->buf.empty() && output.size() == 8 + 2 * large.size(), "direct messages emit every byte once");
    reset();
}
void concurrent_large_messages() {
    reset();
    const std::size_t size = chtest::direct_message_threshold + 11;
    auto buffer = std::make_shared<chtest::PerCaseBuffer>();
    buffer->limit = 64; // every message takes the direct path
    std::vector<std::string> written;
    for (int writer = 0; writer < 4; ++writer) {
        for (int index = 0; index < 25; ++index) {
            std::string message(size, static_cast<char>('a' + writer));
            const std::string tag = std::to_string(writer) + ":" + std::to_string(index) + ";";
            std::copy(tag.begin(), tag.end(), message.begin());
            written.push_back(message);
        }
    }
    std::vector<std::thread> writers;
    for (int writer = 0; writer < 4; ++writer) {
        writers.emplace_back([&, writer] {
            for (int index = 0; index < 25; ++index) chtest::append_output(buffer.get(), written[writer * 25 + index]);
        });
    }
    for (auto& thread : writers) thread.join();
    expect(output.size() == written.size() * size, "every concurrent direct message reached the sink");
    // Splitting the emission into message-sized blocks must yield only whole
    // messages: a cut or an interleaved byte would break a block.
    bool whole = true;
    for (std::size_t block = 0; block * size < output.size(); ++block) {
        const std::string_view part(output.data() + block * size, size);
        whole = whole && std::find(written.begin(), written.end(), part) != written.end();
    }
    expect(whole, "concurrent direct messages are emitted whole, never interleaved");
    expect(buffer->buf.empty(), "concurrent direct messages leave the buffer empty");
    reset();
}
void reentrant_close() {
    reset();
    auto buffer = std::make_shared<chtest::PerCaseBuffer>();
    buffer->limit = 8;
    chtest::set_output_sink([&](std::string_view text) {
        output.append(text);
        std::lock_guard<std::mutex> lock(buffer->mtx);
        buffer->closed = true;
    });
    chtest::append_output(buffer.get(), "123456");
    chtest::append_output(buffer.get(), "789");
    expect(output == "123456789" && buffer->buf.empty(), "closing during flush forwards the pending message");
    reset();
}
}
int main() {
    return verification::main("output regressions", [] {
        formatting_errors();
        random_messages();
        message_growth();
        numeric_messages();
        assertion_lines();
        macro_lines();
        case_lines();
        summary_chunks();
        chunk_boundaries();
        direct_large_messages();
        concurrent_refill();
        concurrent_large_messages();
        reentrant_close();
    });
}
