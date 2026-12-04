#include "chtest.hpp"
#include <array>
#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "psapi.lib")
#endif
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#endif

namespace {
struct Parameter {
    inline static std::size_t copies = 0;
    std::array<char, 512> payload{};
    Parameter() = default;
    Parameter(const Parameter& other) : payload(other.payload) { ++copies; }
};
// Override to zero for unrelated probes, so registration does not pollute
// their peak-memory measurements. The comparison script sets this per mode.
const std::vector<Parameter> parameters([] {
#ifdef _WIN32
    char text[32]{};
    const auto size = GetEnvironmentVariableA("CHTEST_BENCHMARK_PARAMS", text, sizeof(text));
    const char* count = size > 0 && size < sizeof(text) ? text : nullptr;
#else
    const char* count = std::getenv("CHTEST_BENCHMARK_PARAMS");
#endif
    return count ? static_cast<std::size_t>(std::strtoul(count, nullptr, 10)) : std::size_t{512};
}());
const auto registration_start = std::chrono::steady_clock::now();
TEST_CASE_PARAM("parameter", parameters) { CHECK_EQ(param.payload[0], 0); }

const auto registration_ms = std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - registration_start).count();

TEST_CASE("quiet binary assertions") {
    for (int i = 0; i < 200000; ++i) CHECK_EQ(i, i);
}
TEST_CASE("equal sequences") {
    std::vector<int> left(8192, 1), right(left);
    for (int i = 0; i < 256; ++i) {
        left[i] = right[i] = i;
        CHECK_SEQ_EQ(left, right);
    }
}
TEST_CASE("mixed integer sequences") {
    std::vector<int> left(8192, 1);
    std::vector<unsigned> right(8192, 1);
    for (unsigned i = 0; i < 256; ++i) {
        left[i] = static_cast<int>(i);
        right[i] = i;
        CHECK_SEQ_EQ(left, right);
    }
}
TEST_CASE("mixed contains") {
    std::vector<int> values(8192, -1);
    for (unsigned i = 0; i < 256; ++i) {
        values.back() = static_cast<int>(i);
        CHECK_CONTAINS(values, i);
    }
}
TEST_CASE("integer membership") {
    std::vector<int> values(8192, -1);
    for (int i = 0; i < 256; ++i) {
        values.back() = i;
        CHECK_CONTAINS(values, i);
    }
}
TEST_CASE("intentional diagnostics") {
    for (int i = 0; i < 512; ++i) CHECK_EQ(i, -1);
}
TEST_CASE("byte and boolean diagnostics") {
    for (int i = 0; i < 256; ++i) {
        CHECK_EQ(static_cast<unsigned char>(i), -1);
        CHECK_EQ(false, true);
    }
}
TEST_CASE("argument-free mock history") {
    chtest::MockFunction<void()> mock;
    for (int i = 0; i < 250000; ++i) mock();
    CHECK_EQ(mock.timesCalled(), 250000);
    CHECK(mock.calledWith());
}
void visit_branches(int depth) {
    if (depth == 0) { CHECK(true); return; }
    SUBCASE("left branch") { visit_branches(depth - 1); }
    SUBCASE("right branch") { visit_branches(depth - 1); }
}
TEST_CASE("nested binary tree") { visit_branches(6); }
TEST_CASE("buffered output") {
    const std::string line(127, 'x');
    for (int i = 0; i < 100000; ++i) chtest::ts_cout() << line << '\n';
}
TEST_CASE("formatted output") {
    const std::string payload(8192, 'x');
    for (int i = 0; i < 10000; ++i) chtest::ts_cout() << i << ':' << payload << '\n';
}
TEST_CASE("output with stream manipulators") {
    const std::string payload(8192, 'x');
    for (int i = 0; i < 10000; ++i)
        chtest::ts_cout() << std::hex << std::setw(8) << std::setfill('0') << i << ':' << payload << '\n';
}
const std::vector<std::string> subcase_names = [] {
    std::vector<std::string> names;
    for (int i = 0; i < 512; ++i) names.push_back("long subcase name used to expose repeated allocation during matching: " + std::to_string(i));
    return names;
}();
TEST_CASE("many subcases") {
    for (const auto& name : subcase_names) {
        SUBCASE(name.c_str()) { CHECK(true); }
    }
}
double peak_memory_mib() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return static_cast<double>(counters.PeakWorkingSetSize) / 1048576.0;
#elif defined(__unix__) || defined(__APPLE__)
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#ifdef __APPLE__
        return static_cast<double>(usage.ru_maxrss) / 1048576.0;
#else
        return static_cast<double>(usage.ru_maxrss) / 1024.0;
#endif
    }
#endif
    return -1;
}
}
int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "assertions";
    int repetitions = 1;
    if (argc > 2) {
        const std::string_view value(argv[2]);
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), repetitions);
        if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || repetitions < 1 || repetitions > 1000) return 2;
    }
    struct Probe { std::string_view mode; const char* pattern; };
    constexpr Probe probes[]{
        {"assertions", "quiet binary"}, {"verbose", "quiet binary"}, {"verbose-color", "quiet binary"}, {"sequences", "equal sequences"},
        {"mixed-sequences", "mixed integer sequences"}, {"contains", "mixed contains"}, {"integer-contains", "integer membership"},
        {"diagnostics", "intentional diagnostics"}, {"byte-diagnostics", "byte and boolean diagnostics"},
        {"nested", "nested binary tree"}, {"empty-mock", "argument-free mock history"}, {"list", ""}, {"list-long", ""}, {"case-headers", "scheduled"}, {"params", "parameter"}, {"unfiltered", ""},
        {"scheduler", "scheduled"}, {"scheduler-serial", "scheduled"}, {"timed", "scheduled"},
        {"output-cases", "scheduled"}, {"filter", "component/SELECTED"}, {"subcases", "many subcases"},
        {"output", "buffered output"}, {"output-small-buffer", "buffered output"}, {"output-formatted", "formatted output"},
        {"output-manipulators", "output with stream manipulators"}
    };
    const auto probe = std::find_if(std::begin(probes), std::end(probes), [&](const Probe& p) { return p.mode == mode; });
    if (probe == std::end(probes)) return 2;
    const bool listing = mode == "list" || mode == "list-long";
    if (mode == "unfiltered" || listing) chtest::registry().clear();
    std::atomic<int> active{0}, peak{0};
    if (mode == "unfiltered" || mode == "scheduler" || mode == "scheduler-serial" || mode == "timed" ||
        mode == "output-cases" || mode == "case-headers" || listing) {
        for (int i = 0; i < 4096; ++i) {
            std::string name = "scheduled " + std::to_string(i);
            if (mode == "list-long") name.resize(511, 'x');
            chtest::registry().push_back({std::move(name), [&] {
                const int count = active.fetch_add(1) + 1;
                int prior = peak.load();
                while (count > prior && !peak.compare_exchange_weak(prior, count)) {}
                CHECK(true);
                if (mode == "output-cases") {
                    const std::string line(127, 'x');
                    for (int j = 0; j < 16; ++j) chtest::ts_cout() << line << '\n';
                }
                active.fetch_sub(1);
            }, {}, false, {}, 0, 0, nullptr});
        }
    }
    if (mode == "filter") {
        for (int i = 0; i < 32768; ++i) {
            chtest::registry().push_back({"integration/long suite path/component/unselected scenario " + std::to_string(i),
                                         [] { CHECK(false); }, {}, false, {}, 0, 0, nullptr});
        }
        chtest::registry().push_back({"integration/long suite path/component/Selected scenario", [] { CHECK(true); }, {}, false, {}, 0, 0, nullptr});
    }
    std::vector<std::string> options{"benchmark", "--test", probe->pattern, "--threads", mode == "scheduler" ? "4" : "1",
                                     "--repeat", std::to_string(repetitions)};
    if (mode != "verbose-color") options.emplace_back("--no-color");
    if (listing) options.emplace_back("--list");
    if (mode != "verbose" && mode != "verbose-color" && mode != "case-headers") options.emplace_back("--quiet");
    if (mode == "output-small-buffer") { options.emplace_back("--buffer-limit"); options.emplace_back("1024"); }
    if (mode == "timed") { options.emplace_back("--timeout"); options.emplace_back("5000"); }
    std::vector<char*> arguments;
    for (auto& option : options) arguments.push_back(option.data());
    std::size_t output_bytes = 0;
    chtest::set_output_sink([&](std::string_view text) { output_bytes += text.size(); });
    const auto start = std::chrono::steady_clock::now();
    int result = 0;
    const int invocations = listing ? repetitions : 1;
    for (int i = 0; i < invocations && result == 0; ++i)
        result = chtest::run(static_cast<int>(arguments.size()), arguments.data());
    const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    chtest::clear_output_sink();
    std::cout << "mode=" << mode << " elapsed_ms=" << milliseconds << " parameter_copies=" << Parameter::copies
              << " registration_ms=" << registration_ms << " parameter_copy_bytes=" << Parameter::copies * sizeof(Parameter)
              << " peak_memory_mib=" << peak_memory_mib()
              << " peak_cases=" << peak << " output_bytes=" << output_bytes << " checks=" << chtest::agg().checks << '\n';
    if (mode == "diagnostics" || mode == "byte-diagnostics")
        return result == 1 && chtest::agg().failures == 512u * repetitions && !chtest::output_failed() ? 0 : 1;
    return result;
}
