#ifndef CH_TEST_HPP
#define CH_TEST_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <functional>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <charconv>
#include <condition_variable>
#include <cctype>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <cmath>
#include <iterator>
#include <string_view>

namespace chtest {

using count_type = std::uint64_t;

// Output is buffered in bounded chunks; context helpers keep buffers alive.
struct PerCaseBuffer {
    std::string buf;
    std::mutex mtx;
    std::size_t limit = 64 * 1024;
    bool closed = false;
};
inline thread_local PerCaseBuffer* tls_case_out = nullptr;
inline thread_local std::shared_ptr<PerCaseBuffer> tls_case_out_keep;
inline thread_local std::shared_ptr<std::atomic<bool>> tls_case_abort_keep;
inline thread_local std::atomic<bool>* tls_case_abort = nullptr;
inline thread_local std::shared_ptr<std::atomic<count_type>> tls_case_fail_count_keep;
inline thread_local std::atomic<count_type>* tls_case_fail_count = nullptr;
inline thread_local bool tls_in_output_sink = false;
inline std::mutex& global_out_mutex() { static std::mutex m; return m; }
// Constant-initialized process flags: reading them costs one load instead of the
// initialization guard a function-local static would need on every assertion.
inline std::atomic<bool> global_output_failed{false};
inline std::atomic<bool>& output_failed() { return global_output_failed; }

using output_sink_t = std::function<void(std::string_view)>;
// The sink is read under the same recursive mutex that serializes emission, so a
// single locked read replaces a lock-free pointer load that itself takes a global
// lock. A sink may still replace or clear itself while running: emission keeps its
// own copy alive for the call.
inline std::recursive_mutex& output_mutex() { static std::recursive_mutex m; return m; }
inline std::shared_ptr<output_sink_t>& output_sink_slot() {
    static std::shared_ptr<output_sink_t> sink;
    return sink;
}
inline std::shared_ptr<output_sink_t> load_output_sink() {
    std::lock_guard<std::recursive_mutex> lock(output_mutex());
    return output_sink_slot();
}
inline void set_output_sink(output_sink_t sink) {
    auto next = sink ? std::make_shared<output_sink_t>(std::move(sink)) : std::shared_ptr<output_sink_t>{};
    std::lock_guard<std::recursive_mutex> lock(output_mutex());
    output_sink_slot() = std::move(next);
}
inline void clear_output_sink() { set_output_sink({}); }
inline void emit_output(std::string_view s) noexcept {
    if (s.empty()) return;
    // Recursive serialization permits a sink to log through ts_cout(). Nested
    // output goes to stdout so a sink cannot recursively call itself forever.
    try {
        std::lock_guard<std::recursive_mutex> lock(output_mutex());
        const bool in_sink = tls_in_output_sink;
        auto sink = output_sink_slot();
        if (sink && !in_sink) {
            struct Guard { bool& flag; Guard(bool& f) : flag(f) { flag = true; } ~Guard() { flag = false; } } guard(tls_in_output_sink);
            (*sink)(s);
        } else {
            std::cout.write(s.data(), static_cast<std::streamsize>(s.size()));
            if (!std::cout) output_failed().store(true, std::memory_order_relaxed);
        }
    } catch (...) { output_failed().store(true, std::memory_order_relaxed); }
}
// A message this large pays for its own sink call: copying it into the case
// buffer costs at least as much as the call itself, and emitting it right away
// never keeps the bytes alive in the buffer. Smaller messages still coalesce
// into bounded chunks.
inline constexpr std::size_t direct_message_threshold = 4096;
inline void append_output(PerCaseBuffer* buffer, std::string_view text) {
    if (text.empty()) return;
    if (!buffer || tls_in_output_sink) { emit_output(text); return; }
    std::unique_lock<std::mutex> lock(buffer->mtx);
    for (;;) {
        if (buffer->closed || text.size() >= buffer->limit || text.size() >= direct_message_threshold) {
            if (buffer->buf.empty()) {
                lock.unlock();
            } else {
                std::string ready;
                ready.swap(buffer->buf);
                lock.unlock();
                emit_output(ready);
            }
            emit_output(text);
            return;
        }
        if (buffer->buf.size() <= buffer->limit - text.size()) {
            buffer->buf.append(text.data(), text.size());
            return;
        }
        std::string ready;
        ready.swap(buffer->buf);
        // Never invoke user callbacks while holding the buffer mutex.
        lock.unlock();
        emit_output(ready);
        ready.clear();
        lock.lock();
        // Reuse flushed storage when no other producer has filled this buffer.
        // Otherwise recheck room/closure before appending the pending message.
        if (!buffer->closed && buffer->buf.empty()) buffer->buf.swap(ready);
    }
}
// Integers are spelled directly by std::to_chars while a message has no
// formatting state, which skips constructing a stream, its buffer, and the
// locale copies for the most common operand. `ostream << int` only differs from
// to_chars when the global locale groups digits, and that is decided once here.
inline std::atomic<int> global_integer_spelling{-1}; // -1 unknown, 0 use the stream, 1 direct
inline bool direct_integer_spelling() {
    int observed = global_integer_spelling.load(std::memory_order_relaxed);
    if (observed < 0) {
        const std::locale global;
        const bool plain = std::has_facet<std::numpunct<char>>(global) &&
                           std::use_facet<std::numpunct<char>>(global).grouping().empty();
        // Concurrent probes compute the same answer; a relaxed store publishes it.
        observed = plain ? 1 : 0;
        global_integer_spelling.store(observed, std::memory_order_relaxed);
    }
    return observed == 1;
}
// Only the integer types `ostream` spells as plain decimal digits qualify: the
// character-like types print as characters, and bool stays on the stream path.
template <typename T> struct is_direct_integer : std::bool_constant<
    std::is_same_v<T, short> || std::is_same_v<T, unsigned short> ||
    std::is_same_v<T, int> || std::is_same_v<T, unsigned int> ||
    std::is_same_v<T, long> || std::is_same_v<T, unsigned long> ||
    std::is_same_v<T, long long> || std::is_same_v<T, unsigned long long>> {};
class ts_ostream_proxy {
    // One contiguous message for plain and formatted writes. Only its
    // initialized prefix is exposed to the sink.
    struct MessageBuffer {
        char local[256];
        std::unique_ptr<char[]> heap;
        char* data = local;
        std::size_t size = 0;
        std::size_t capacity = sizeof(local);
        void append_growing(std::string_view value) {
            constexpr auto max = std::numeric_limits<std::size_t>::max();
            if (value.size() > max - size) throw std::length_error("output message too large");
            const auto needed = size + value.size();
            // Round the first allocation up to leave space for short suffixes.
            constexpr std::size_t alignment = 16;
            auto next_capacity = needed <= max - alignment ? (needed / alignment + 1) * alignment : needed;
            if (heap && capacity <= max / 2) next_capacity = std::max(next_capacity, capacity * 2);
            // Both copies initialize exactly the bytes exposed to the sink.
            std::unique_ptr<char[]> next(new char[next_capacity]);
            std::memcpy(next.get(), data, size);
            std::memcpy(next.get() + size, value.data(), value.size());
            heap = std::move(next);
            data = heap.get();
            size = needed;
            capacity = next_capacity;
        }
        void append(std::string_view value) {
            if (value.empty()) return;
            if (value.size() > capacity - size) {
                append_growing(value);
                return;
            }
            std::memcpy(data + size, value.data(), value.size());
            size += value.size();
        }
        void push_back(char value) {
            if (size == capacity) {
                append_growing({&value, 1});
                return;
            }
            data[size++] = value;
        }
    } message;
    struct appending_buffer : std::streambuf {
        MessageBuffer& target;
        explicit appending_buffer(MessageBuffer& storage) : target(storage) {}
    protected:
        int_type overflow(int_type ch) override {
            if (!traits_type::eq_int_type(ch, traits_type::eof()))
                target.push_back(traits_type::to_char_type(ch));
            return traits_type::not_eof(ch);
        }
        std::streamsize xsputn(const char* data, std::streamsize count) override {
            target.append({data, static_cast<std::size_t>(count)});
            return count;
        }
    };
    // Construct the stream only when an operand needs its locale or formatting
    // state. Its streambuf appends to the same message as plain insertions.
    struct FormattedState {
        appending_buffer buffer;
        std::ostream stream;
        explicit FormattedState(MessageBuffer& storage) : buffer(storage), stream(&buffer) {}
    };
    std::optional<FormattedState> state;
    std::ostream& formatted() {
        if (!state) state.emplace(message);
        return state->stream;
    }
    // A healthy stream with no pending width writes the operand bytes unchanged,
    // so the sentry/padding path can be skipped without changing output.
    bool plain_insertion() const {
        return !state || (state->stream.good() && state->stream.width() == 0);
    }
public:
    // A user-provided constructor leaves the unused inline bytes uninitialized.
    ts_ostream_proxy() noexcept {}
    // The in-place stream and the message buffer must not be duplicated or moved.
    ts_ostream_proxy(const ts_ostream_proxy&) = delete;
    ts_ostream_proxy& operator=(const ts_ostream_proxy&) = delete;
    ts_ostream_proxy(ts_ostream_proxy&&) = delete;
    ts_ostream_proxy& operator=(ts_ostream_proxy&&) = delete;
    // Text-only messages need no locale, stream buffer, or final str() copy.
    ts_ostream_proxy& operator<<(std::string_view value) {
        if (plain_insertion()) message.append(value);
        else state->stream << value;
        return *this;
    }
    ts_ostream_proxy& operator<<(const std::string& value) { return *this << std::string_view(value); }
    ts_ostream_proxy& operator<<(const char* value) {
        if (!value) formatted() << value;
        else *this << std::string_view(value);
        return *this;
    }
    ts_ostream_proxy& operator<<(char value) {
        if (plain_insertion()) message.push_back(value);
        else state->stream << value;
        return *this;
    }
    // Direct decimal spelling of an integer keeps short numeric messages in the
    // inline buffer and out of the stream. A stream already in use means a
    // manipulator or another type set formatting state, so it takes over.
    template <typename T, std::enable_if_t<is_direct_integer<T>::value, int> = 0>
    ts_ostream_proxy& operator<<(T value) {
        if (!state && direct_integer_spelling()) {
            constexpr std::size_t max_digits = std::numeric_limits<T>::digits10 + 2;
            if (message.capacity - message.size >= max_digits) {
                auto* first = message.data + message.size;
                message.size += static_cast<std::size_t>(std::to_chars(first, first + max_digits, value).ptr - first);
                return *this;
            }
            char digits[max_digits];
            const auto spelled = std::to_chars(digits, digits + sizeof(digits), value);
            if (spelled.ec == std::errc{}) {
                message.append(std::string_view(digits, static_cast<std::size_t>(spelled.ptr - digits)));
                return *this;
            }
        }
        formatted() << value;
        return *this;
    }
    template <typename T, std::enable_if_t<!is_direct_integer<T>::value, int> = 0>
    ts_ostream_proxy& operator<<(const T& value) { formatted() << value; return *this; }
    ts_ostream_proxy& operator<<(std::ostream& (*manip)(std::ostream&)) { formatted() << manip; return *this; }
    ~ts_ostream_proxy() noexcept {
        try {
            if (state) {
                const bool healthy = static_cast<bool>(state->stream);
                state.reset();
                if (!healthy) output_failed().store(true, std::memory_order_relaxed);
            }
            append_output(tls_case_out, {message.data, message.size});
        }
        catch (...) { output_failed().store(true, std::memory_order_relaxed); }
    }
};
inline ts_ostream_proxy ts_cout() { return ts_ostream_proxy(); }
struct case_output_collector {
    std::shared_ptr<PerCaseBuffer> buf;
    PerCaseBuffer* previous;
    std::shared_ptr<PerCaseBuffer> previous_keep;
    explicit case_output_collector(std::size_t limit = 64 * 1024)
        : case_output_collector(std::make_shared<PerCaseBuffer>(), limit) {}
    case_output_collector(std::shared_ptr<PerCaseBuffer> buffer, std::size_t limit)
        : buf(std::move(buffer)), previous(tls_case_out), previous_keep(tls_case_out_keep) {
        buf->limit = limit;
        tls_case_out_keep = buf;
        tls_case_out = buf.get();
    }
    ~case_output_collector() noexcept {
        tls_case_out = previous;
        tls_case_out_keep = std::move(previous_keep);
        try {
            std::string text;
            {
                std::lock_guard<std::mutex> lock(buf->mtx);
                buf->closed = true;
                if (buf->buf.empty()) return;
                text.swap(buf->buf);
            }
            append_output(previous, text);
            // Recycled case storage can reuse this allocation on the next case.
            // Keep callbacks outside the lock; closed buffers forward late writes.
            text.clear();
            std::lock_guard<std::mutex> lock(buf->mtx);
            if (text.capacity() > buf->buf.capacity()) buf->buf.swap(text);
        } catch (...) { output_failed().store(true, std::memory_order_relaxed); }
    }
    case_output_collector(const case_output_collector&) = delete;
    case_output_collector& operator=(const case_output_collector&) = delete;
};

// ---------- Unique name helpers ----------
#define CH_TEST_CONCAT_INNER(a,b) a##b
#define CH_TEST_CONCAT(a,b) CH_TEST_CONCAT_INNER(a,b)
#define CH_TEST_UNIQUE_NAME(base) CH_TEST_CONCAT(base, __COUNTER__)

// ---------- Config ----------
struct Config {
    std::string pattern;
    bool help = false;
    bool timings = false;
    std::size_t buffer_limit = 64 * 1024;
    std::vector<std::string> any_tags, all_tags, excluded_tags;
    bool untagged_only = false;
    bool list_all = false;      // --list
    bool list_cases = false;    // --cases
    int repeat = 1;             // --repeat N
    bool shuffle = false;       // --shuffle <seed>
    unsigned seed = 0;
    bool quiet = false;         // --quiet
    bool no_color = false;      // --no-color
    bool no_buffer = false;     // --no-buffer
    int timeout_ms = 0;         // --timeout
    int threads = 1;            // --threads N
    int default_retries = 0;    // --retries N (global fallback)
    int slow_ms = 0;            // --slow-threshold N (ms) - mark cases slower than this
    enum class TagMode { None, Any, All, NoTag, NotAny } tag_mode = TagMode::None;
    std::vector<std::string> tags; // tags to filter on (mode-dependent)
};

// ---------- Color ----------
struct Color {
    bool enabled = true;
    static Color& instance() { static Color c; return c; }
    void set_enabled(bool e) { enabled = e; }
    // return raw ANSI codes so callers can include them in a single ts_cout() expression
    const char* red_code()    const { return "\033[31m"; }
    const char* green_code()  const { return "\033[32m"; }
    const char* yellow_code() const { return "\033[33m"; }
    const char* blue_code()   const { return "\033[34m"; }
    const char* dim_code()    const { return "\033[2m"; }
    const char* reset_code()  const { return "\033[0m"; }

    // backwards-compatible void methods: still emit via ts_cout()
    void red()   { if(enabled) ts_cout() << red_code(); }
    void green() { if(enabled) ts_cout() << green_code(); }
    void yellow(){ if(enabled) ts_cout() << yellow_code(); }
    void blue()  { if(enabled) ts_cout() << blue_code(); }
    void dim()   { if(enabled) ts_cout() << dim_code(); }
    void reset() { if(enabled) ts_cout() << reset_code(); }
};


// ---------- Environment ----------
struct Environment {
    virtual ~Environment() = default;
    virtual void setUp() {}
    virtual void tearDown() {}
};
inline Environment*& global_env() { static Environment* env=nullptr; return env; }

#define CHTEST_SET_ENV(ENVOBJ) ::chtest::global_env() = &(ENVOBJ);


// ---------- Test case & registry ----------
struct SubcaseId {
    std::string name;
    const char* file = "";
    int line = 0;
    bool operator==(const SubcaseId& other) const {
        return line == other.line && name == other.name && std::string_view(file) == other.file;
    }
};
struct Subcase {
    // The leaf id at path.back() is also the display name; storing it twice would
    // duplicate every discovered name.
    std::vector<SubcaseId> path;
    const SubcaseId& leaf() const { return path.back(); }
};

struct TestCase {
    std::string name;
    std::function<void()> fn;
    std::vector<Subcase> subcases; // collected in discovery
    bool is_fixture = false;
    std::vector<std::string> tags; // optional tags for filtering
    int priority = 0; // higher runs first
    int retries = 0;  // per-case retry count (number of retries after first attempt)
    std::function<bool()> skip_if = nullptr; // dynamic runtime skip predicate
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> R;
    return R;
}

struct TestRegistrar {
    // Backwards-compatible constructor: existing macros still work.
    TestRegistrar(const char* name,
                  std::function<void()> fn,
                  bool fixture = false,
                  std::vector<std::string> tags = {},
                  int priority = 0,
                  int retries = 0,
                  std::function<bool()> skip_if = nullptr) {
        registry().push_back({name, std::move(fn), {}, fixture, std::move(tags), priority, retries, std::move(skip_if)});
    }
};

// Convenience registration macros that accept priority/retries/skip predicate
#define TEST_CASE_PRIO(NAME, PRIO) TEST_CASE_PRIORITY(NAME, PRIO)

// Helper macros to register with explicit priority or retries or skip predicate
#define TEST_CASE_WITH_OPTS_IMPL(NAME, PRIO, RETRIES, SKIP_PRED, CH_TEST_FN, CH_TEST_REG) \
    static void CH_TEST_FN(); \
    static ::chtest::TestRegistrar CH_TEST_REG{ NAME, CH_TEST_FN, false, std::vector<std::string>(), PRIO, RETRIES, SKIP_PRED }; \
    static void CH_TEST_FN()

#define TEST_CASE_WITH_OPTS(NAME, PRIO, RETRIES, SKIP_PRED) \
TEST_CASE_WITH_OPTS_IMPL(NAME, PRIO, RETRIES, SKIP_PRED, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG))



#define TEST_CASE_PRIORITY_IMPL(NAME, PRIO, CH_TEST_FN, CH_TEST_REG) \
    static void CH_TEST_FN(); \
    static ::chtest::TestRegistrar CH_TEST_REG{ NAME, CH_TEST_FN, false, std::vector<std::string>(), PRIO, 0, nullptr }; \
    static void CH_TEST_FN()

#define TEST_CASE_PRIORITY(NAME, PRIO) \
TEST_CASE_PRIORITY_IMPL(NAME, PRIO, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG))



#define TEST_CASE_RETRY_IMPL(NAME, N, CH_TEST_FN, CH_TEST_REG) \
    static void CH_TEST_FN(); \
    static ::chtest::TestRegistrar CH_TEST_REG{ NAME, CH_TEST_FN, false, std::vector<std::string>(), 0, N, nullptr }; \
    static void CH_TEST_FN()

#define TEST_CASE_RETRY(NAME, N) \
TEST_CASE_RETRY_IMPL(NAME, N, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG))



#define TEST_CASE_SKIP_IF_IMPL(NAME, PRED,CH_TEST_FN, CH_TEST_REG) \
    static void CH_TEST_FN(); \
    static ::chtest::TestRegistrar CH_TEST_REG{ NAME, CH_TEST_FN, false, std::vector<std::string>(), 0, 0, std::function<bool()>([](){ return (PRED); }) }; \
    static void CH_TEST_FN()

#define TEST_CASE_SKIP_IF(NAME, PRED) \
TEST_CASE_SKIP_IF_IMPL(NAME, PRED, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG))


// ---------- Global subcase routing state ----------
enum class SubcaseMode { Normal, Discovery, Active };

// Maps a path hash to vector positions during discovery. A flat, open-addressed
// table keeps one contiguous allocation instead of a node per entry, so cases
// with hundreds of subcases avoid per-entry allocation and pointer chasing.
class SubcaseIndex {
    struct Slot {
        std::size_t hash = 0;
        std::size_t position = 0; // zero marks an empty slot; holds position + 1
    };
    std::vector<Slot> slots_;
    std::size_t count_ = 0;
    static std::size_t slots_for(std::size_t entries) {
        std::size_t slots = 8;
        while (slots < entries * 2) slots *= 2;
        return slots;
    }
    void rehash(std::size_t slots) {
        std::vector<Slot> grown(slots);
        for (const auto& slot : slots_) {
            if (!slot.position) continue;
            std::size_t index = slot.hash & (slots - 1);
            while (grown[index].position) index = (index + 1) & (slots - 1);
            grown[index] = slot;
        }
        slots_.swap(grown);
    }
public:
    bool empty() const { return count_ == 0; }
    std::size_t size() const { return count_; }
    // Prepares room for `entries` positions at a load factor of at most one half.
    void reserve(std::size_t entries) {
        const auto slots = slots_for(entries);
        if (slots_.size() < slots) rehash(slots);
    }
    void insert(std::size_t hash, std::size_t position) {
        if (slots_.empty() || (count_ + 1) * 2 > slots_.size()) reserve(count_ + 1);
        std::size_t index = hash & (slots_.size() - 1);
        while (slots_[index].position) index = (index + 1) & (slots_.size() - 1);
        slots_[index] = Slot{hash, position + 1};
        ++count_;
    }
    // Calls `visit(position)` for every recorded position with this hash, stopping
    // when it returns true. Linear probing guarantees an empty slot ends the
    // cluster, and nothing is ever erased.
    template <typename Visit>
    void for_candidates(std::size_t hash, Visit&& visit) const {
        if (slots_.empty()) return;
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t index = hash & mask; slots_[index].position; index = (index + 1) & mask) {
            if (slots_[index].hash == hash && visit(slots_[index].position - 1)) return;
        }
    }
};

struct RouteState {
    SubcaseMode mode = SubcaseMode::Normal;
    const char* active_name = nullptr;
    TestCase* current_case = nullptr;
    bool in_subcase = false;
    const std::vector<SubcaseId>* active_path = nullptr;
    std::vector<SubcaseId> path;
    SubcaseIndex* discovery_index = nullptr;
    std::size_t entered_depth = 0;
};
// A null pointer represents the default Normal route on threads that have
// never entered the runner. Reading it does not initialize the path vector.
inline thread_local RouteState* current_route = nullptr;
inline RouteState& route() {
    if (!current_route) {
        static thread_local RouteState state;
        current_route = &state;
    }
    return *current_route;
}
inline bool assertions_enabled() {
    if (!current_route) return false;
    const auto& rt = *current_route;
    return rt.mode == SubcaseMode::Discovery ||
        (rt.mode == SubcaseMode::Active && rt.in_subcase &&
         (!rt.active_path || rt.path.size() == rt.active_path->size()));
}
inline std::size_t subcase_hash_append(std::size_t hash, std::string_view name, std::string_view file, int line) {
    const auto combine = [&](std::size_t value) { hash ^= value + std::size_t{0x9e3779b9} + (hash << 6) + (hash >> 2); };
    combine(std::hash<std::string_view>{}(name));
    combine(std::hash<std::string_view>{}(file));
    combine(static_cast<std::size_t>(line));
    return hash;
}
inline std::size_t subcase_path_hash(const std::vector<SubcaseId>& path) {
    std::size_t hash = 0;
    for (const auto& id : path) hash = subcase_hash_append(hash, id.name, id.file, id.line);
    return hash;
}
// Compares a stored id with the caller's source location. The line short-circuits
// the common mismatch, and the name is compared in a single pass that never reads
// past either string's terminator.
inline bool subcase_id_matches(const SubcaseId& id, const char* name, const char* file, int line) {
    if (id.line != line) return false;
    if (std::strcmp(id.name.c_str(), name) != 0) return false;
    // Pointer equality holds for the same `__FILE__` literal; content is the fallback.
    return id.file == file || std::string_view(id.file) == file;
}
inline bool discover_subcase(RouteState& rt, const char* name, const char* file, int line) {
    auto& subcases = rt.current_case->subcases;
    const auto same_path = [&](const Subcase& sc) {
        return sc.path.size() == rt.path.size() + 1 && subcase_id_matches(sc.leaf(), name, file, line) &&
               std::equal(rt.path.begin(), rt.path.end(), sc.path.begin());
    };
    // Small cases keep the allocation-free linear path. Large discoveries
    // use an index of vector positions, with full equality on hash collisions.
    auto* index = rt.discovery_index;
    const bool indexed = index && subcases.size() >= 32;
    std::size_t hash = 0;
    if (indexed) {
        if (index->empty()) {
            index->reserve(subcases.size());
            for (std::size_t i = 0; i < subcases.size(); ++i)
                index->insert(subcase_path_hash(subcases[i].path), i);
        }
        hash = subcase_hash_append(subcase_path_hash(rt.path), name, file, line);
        bool duplicate = false;
        index->for_candidates(hash, [&](std::size_t position) {
            if (same_path(subcases[position])) { duplicate = true; return true; }
            return false;
        });
        if (duplicate) return false;
    } else if (std::any_of(subcases.begin(), subcases.end(), same_path)) return false;
    std::vector<SubcaseId> path;
    path.reserve(rt.path.size() + 1);
    path.insert(path.end(), rt.path.begin(), rt.path.end());
    path.push_back({name, file, line});
    subcases.push_back({std::move(path)});
    if (indexed) index->insert(hash, subcases.size() - 1);
    return true;
}
// Takes the routing state by reference so one caller-side lookup serves the whole
// decision; every sibling subcase statement re-evaluates this in replays.
inline bool subcase_enter(RouteState& rt, const char* name, const char* file = "", int line = 0) {
    if (rt.mode == SubcaseMode::Active && rt.active_path && rt.path.size() < rt.active_path->size()) {
        if (rt.entered_depth > rt.path.size() ||
            !subcase_id_matches((*rt.active_path)[rt.path.size()], name, file, line)) return false;
        rt.entered_depth = rt.path.size() + 1;
        return true;
    }
    if (rt.current_case && (rt.mode == SubcaseMode::Discovery ||
                           (rt.mode == SubcaseMode::Active && rt.in_subcase))) {
        if (!discover_subcase(rt, name, file, line)) return false;
    }
    return rt.mode == SubcaseMode::Active && !rt.active_path && rt.active_name &&
           std::string_view(rt.active_name) == name;
}
struct ScopedSubcaseFlag {
    bool active = true;
    bool pushed = false;
    bool touched = false;
    bool previous = false;
    ScopedSubcaseFlag() {
        auto& rt = route();
        previous = rt.in_subcase;
        rt.in_subcase = true;
        touched = true;
    }
    ScopedSubcaseFlag(const char* name, const char* file, int line) {
        // One routing lookup per guard, and none at all on destruction unless this
        // guard entered: a guard that declined changed no routing state.
        auto& rt = route();
        previous = rt.in_subcase;
        active = subcase_enter(rt, name, file, line);
        if (active) {
            enter_path(rt, name, file, line);
        }
    }
private:
    void enter_path(RouteState& rt, const char* name, const char* file, int line) {
        rt.path.push_back({name, file, line});
        rt.in_subcase = true;
        pushed = touched = true;
    }
public:
    ~ScopedSubcaseFlag() {
        if (!touched) return;
        auto& rt = route();
        if (pushed) rt.path.pop_back();
        rt.in_subcase = previous;
    }
};
struct AssertionFailure : std::exception {
    const char* what() const noexcept override { return "REQUIRE failed"; }
};
template <typename F> bool invoke_guarded(F&& fn, const char* description);

// A full RAII snapshot also restores the per-case failure counter on exceptions.
struct CaseContext {
    RouteState routing = route();
    PerCaseBuffer* out = tls_case_out;
    std::shared_ptr<PerCaseBuffer> out_keep = tls_case_out_keep;
    std::atomic<bool>* abort = tls_case_abort;
    std::shared_ptr<std::atomic<bool>> abort_keep = tls_case_abort_keep;
    std::atomic<count_type>* failures = tls_case_fail_count;
    std::shared_ptr<std::atomic<count_type>> failures_keep = tls_case_fail_count_keep;
    void install() const {
        route() = routing;
        tls_case_out = out; tls_case_out_keep = out_keep;
        tls_case_abort = abort; tls_case_abort_keep = abort_keep;
        tls_case_fail_count = failures; tls_case_fail_count_keep = failures_keep;
    }
    void restore() noexcept {
        route() = std::move(routing);
        tls_case_out = out; tls_case_out_keep = std::move(out_keep);
        tls_case_abort = abort; tls_case_abort_keep = std::move(abort_keep);
        tls_case_fail_count = failures; tls_case_fail_count_keep = std::move(failures_keep);
    }
};
struct ContextRestore {
    CaseContext previous;
    ~ContextRestore() { previous.restore(); }
};
template <typename F>
inline auto with_current_case_context(F&& f, std::shared_ptr<std::atomic<bool>> abort_keep = nullptr) {
    CaseContext context;
    // Subcases may only be registered by the case runner, never by a child.
    context.routing.current_case = nullptr;
    context.routing.discovery_index = nullptr;
    if (abort_keep) { context.abort_keep = std::move(abort_keep); context.abort = context.abort_keep.get(); }
    return [context = std::move(context), fn = std::forward<F>(f)]() mutable -> decltype(auto) {
        ContextRestore guard;
        context.install();
        return std::invoke(fn);
    };
}
inline std::shared_ptr<std::atomic<bool>> make_case_abort() {
    return std::make_shared<std::atomic<bool>>(false);
}
template <typename Fn, typename... Args>
inline std::thread spawn_with_context(std::shared_ptr<std::atomic<bool>> abort_keep, Fn&& fn, Args&&... args) {
    auto task = [fn = std::forward<Fn>(fn), args = std::make_tuple(std::forward<Args>(args)...)]() mutable {
        invoke_guarded([&] { std::apply(std::move(fn), std::move(args)); }, "uncaught exception in child thread");
    };
    return std::thread(with_current_case_context(std::move(task), std::move(abort_keep)));
}
template <typename Fn, typename... Args,
          std::enable_if_t<!std::is_same_v<std::decay_t<Fn>, std::shared_ptr<std::atomic<bool>>>, int> = 0>
inline std::thread spawn_with_context(Fn&& fn, Args&&... args) {
    return spawn_with_context(std::shared_ptr<std::atomic<bool>>{}, std::forward<Fn>(fn), std::forward<Args>(args)...);
}

// ---------- Pretty printing helpers ----------
template <typename T>
struct is_streamable {
private:
    template <typename U>
    static auto test(int) -> decltype(std::declval<std::ostream&>() << std::declval<const U&>(), std::true_type{});
    template <typename>
    static auto test(...) -> std::false_type;
public:
    static constexpr bool value = decltype(test<T>(0))::value;
};

template <typename T>
std::string to_string_any(const T& v) {
    if constexpr (is_streamable<T>::value) {
        try {
            if constexpr (is_direct_integer<T>::value) {
                // A custom num_put facet can change even ungrouped decimal output.
                if (std::locale() == std::locale::classic()) {
                    char digits[std::numeric_limits<T>::digits10 + 3];
                    const auto end = std::to_chars(digits, digits + sizeof(digits), v).ptr;
                    return std::string(digits, end);
                }
            } else if constexpr (std::is_same_v<T, char> || std::is_same_v<T, signed char> || std::is_same_v<T, unsigned char>) {
                return std::string(1, static_cast<char>(v));
            } else if constexpr (std::is_same_v<T, bool>) {
                if (std::locale() == std::locale::classic()) return v ? "1" : "0";
            } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>) {
                return std::string(v);
            }
            std::ostringstream oss;
            oss << v;
            return oss ? std::move(oss).str() : "<formatting failed>";
        } catch (const AssertionFailure&) { throw; }
        catch (const std::exception&) { return "<formatting threw>"; }
        catch (...) { return "<formatting threw>"; }
    } else {
        return "<value>";
    }
}

// ---------- Result aggregation ----------
template <typename T>
class ThreadSafeVector {
public:
    // 类型别名，兼容 std::vector 习惯
    using value_type = T;
    using size_type = typename std::vector<T>::size_type;
    using reference = T&;
    using const_reference = const T&;
    using iterator = typename std::vector<T>::iterator;  // 仅内部使用
    using const_iterator = typename std::vector<T>::const_iterator;
    // using difference_type = typename std::vector<T>::difference_type;

    // 默认构造/析构/移动/拷贝（均线程安全）
    ThreadSafeVector() = default;
    ~ThreadSafeVector() = default;

    // 拷贝构造（加锁保证源容器只读）
    ThreadSafeVector(const ThreadSafeVector& other) {
        std::lock_guard<std::mutex> lock(other.mtx_);
        data_ = other.data_;
    }

    // 拷贝赋值（避免自赋值 + 加锁）
    ThreadSafeVector& operator=(const ThreadSafeVector& other) {
        if (this != &other) {
            // 双锁顺序：先锁地址小的，避免死锁（可选优化）
            std::lock(mtx_, other.mtx_);
            std::lock_guard<std::mutex> lock_this(mtx_, std::adopt_lock);
            std::lock_guard<std::mutex> lock_other(other.mtx_, std::adopt_lock);
            data_ = other.data_;
        }
        return *this;
    }

    // 移动构造/赋值（无需锁，移动后原容器为空）
    ThreadSafeVector(ThreadSafeVector&& other) noexcept {
        std::lock_guard<std::mutex> lock(other.mtx_);
        data_ = std::move(other.data_);
    }

    ThreadSafeVector& operator=(ThreadSafeVector&& other) noexcept {
        if (this != &other) {
            std::lock(mtx_, other.mtx_);
            std::lock_guard<std::mutex> lock_this(mtx_, std::adopt_lock);
            std::lock_guard<std::mutex> lock_other(other.mtx_, std::adopt_lock);
            data_ = std::move(other.data_);
        }
        return *this;
    }

    std::vector<T> to_vector() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_;
    }
    [[deprecated("Use to_vector() or for_each(); iterators require external synchronization")]]
    iterator begin() {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.begin();
    }

    [[deprecated("Use to_vector() or for_each(); iterators require external synchronization")]]
    iterator end() {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.end();
    }

    [[deprecated("Use to_vector() or for_each(); iterators require external synchronization")]]
    const_iterator begin() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.begin();
    }
    [[deprecated("Use to_vector() or for_each(); iterators require external synchronization")]]
    const_iterator end() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.end();
    }

    // ========== 核心操作 ==========
    // 1. 添加元素（push_back/emplace_back）
    void push_back(const T& value) {
        std::lock_guard<std::mutex> lock(mtx_);
        data_.push_back(value);
    }

    void push_back(T&& value) {
        std::lock_guard<std::mutex> lock(mtx_);
        data_.push_back(std::move(value));
    }

    template <typename... Args>
    void emplace_back(Args&&... args) {
        std::lock_guard<std::mutex> lock(mtx_);
        data_.emplace_back(std::forward<Args>(args)...);
    }

    // 2. 访问元素（at/operator[]，at 带越界检查）
    T at(size_type index) const {
        std::lock_guard<std::mutex> lock(mtx_);
        if (index >= data_.size()) {
            throw std::out_of_range("ThreadSafeVector: index out of range");
        }
        return data_[index];  // 返回拷贝，避免外部持有引用
    }

    // 注意：operator[] 不返回引用（否则线程不安全），返回拷贝
    T operator[](size_type index) const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_[index];
    }

    // 3. 获取首/尾元素（返回拷贝）
    T front() const {
        std::lock_guard<std::mutex> lock(mtx_);
        if (data_.empty()) {
            throw std::runtime_error("ThreadSafeVector: front() on empty vector");
        }
        return data_.front();
    }

    T back() const {
        std::lock_guard<std::mutex> lock(mtx_);
        if (data_.empty()) {
            throw std::runtime_error("ThreadSafeVector: back() on empty vector");
        }
        return data_.back();
    }

    // 4. 删除元素（pop_back/erase/clear）
    void pop_back() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!data_.empty()) {
            data_.pop_back();
        }
    }

    // 删除指定索引的元素（返回是否删除成功）
    bool erase(size_type index) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (index >= data_.size()) {
            return false;
        }
        data_.erase(data_.begin() + index);
        return true;
    }

    void clear(bool release_memory = false) {
        std::lock_guard<std::mutex> lock(mtx_);
        data_.clear();
        if (release_memory) std::vector<T>().swap(data_);
    }

    // 5. 容量操作
    size_type size() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.size();
    }

    bool empty() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.empty();
    }

    void reserve(size_type new_cap) {
        std::lock_guard<std::mutex> lock(mtx_);
        data_.reserve(new_cap);
    }

    size_type capacity() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return data_.capacity();
    }

    // 6. 批量遍历（核心！避免频繁加锁，回调内操作元素）
    // 回调函数签名：void(const T&) 或 void(T&)
    template <typename Func>
    void for_each(Func&& func) {
        std::lock_guard<std::mutex> lock(mtx_);
        std::for_each(data_.begin(), data_.end(), std::forward<Func>(func));
    }

    // 7. 查找元素（返回第一个匹配的索引，无则返回 size()）
    template <typename Pred>
    size_type find_if(Pred&& pred) const {
        std::lock_guard<std::mutex> lock(mtx_);
        auto it = std::find_if(data_.begin(), data_.end(), std::forward<Pred>(pred));
        return it != data_.end() ? (it - data_.begin()) : data_.size();
    }

    // 8. 替换指定索引的元素（返回是否成功）
    bool replace(size_type index, const T& value) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (index >= data_.size()) {
            return false;
        }
        data_[index] = value;
        return true;
    }

    bool replace(size_type index, T&& value) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (index >= data_.size()) {
            return false;
        }
        data_[index] = std::move(value);
        return true;
    }

private:
    mutable std::mutex mtx_;          // mutable 允许 const 成员函数加锁
    std::vector<T> data_;             // 底层容器
};

struct Aggregates {
    std::atomic<count_type> cases = 0;
    std::atomic<count_type> skipped = 0;
    std::atomic<count_type> failed_cases = 0;
    std::atomic<count_type> retried_failures = 0;
    std::atomic<count_type> subcases = 0;
    std::atomic<count_type> checks = 0;
    std::atomic<count_type> failures = 0;
    std::atomic<count_type> timeouts = 0; // number of subcase or case timeouts observed
    std::atomic<count_type> retries = 0;  // number of retry attempts performed
    std::atomic<count_type> slow_cases = 0; // number of cases detected as slow
    ThreadSafeVector<std::pair<std::string,double>> slow_case_info; // name + duration ms
    ThreadSafeVector<std::pair<std::string, double>> case_times;
    ThreadSafeVector<std::pair<std::string, double>> subcase_times;
};



inline Aggregates& agg() { static Aggregates A; return A; }


template<typename Signature>
class MockFunction;


template<typename Ret, typename... Args>
class MockFunction<Ret(Args...)> {
    struct Implementation {
        std::function<Ret(Args...)> fn;
        std::recursive_mutex mutex;
        explicit Implementation(std::function<Ret(Args...)> f) : fn(std::move(f)) {}
    };
    std::shared_ptr<Implementation> impl;
    mutable std::mutex mtx;
    std::size_t call_count = 0;
    using Call = std::tuple<std::decay_t<Args>...>;
    static constexpr bool can_record = (std::is_copy_constructible_v<std::decay_t<Args>> && ...);
    bool record_calls = can_record;
    std::size_t history_limit = std::numeric_limits<std::size_t>::max();
    // Every recorded argument-free invocation has the same empty tuple.
    static constexpr bool empty_call = sizeof...(Args) == 0;
    std::conditional_t<empty_call, std::size_t, std::vector<Call>> calls{};
public:
    MockFunction() = default;
    explicit MockFunction(std::function<Ret(Args...)> f) { setImpl(std::move(f)); }
    void setImpl(std::function<Ret(Args...)> f) {
        auto next = f ? std::make_shared<Implementation>(std::move(f)) : nullptr;
        std::lock_guard<std::mutex> lock(mtx);
        impl.swap(next);
    }
    Ret operator()(Args... args) {
        std::shared_ptr<Implementation> current;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if constexpr (empty_call) {
                if (record_calls && calls < history_limit) ++calls;
            } else if constexpr (can_record) {
                if (record_calls && calls.size() < history_limit) calls.emplace_back(args...);
            }
            ++call_count;
            if constexpr (std::is_void_v<Ret>) {
                if (!impl) return; // Recording completed under the lock.
            }
            current = impl;
        }
        if (current) {
            std::lock_guard<std::recursive_mutex> lock(current->mutex);
            return current->fn(std::forward<Args>(args)...);
        }
        if constexpr (!std::is_void_v<Ret>) {
            if constexpr (std::is_default_constructible_v<Ret>) return Ret{};
            else throw std::bad_function_call();
        }
    }
    std::size_t timesCalled() const { std::lock_guard<std::mutex> lock(mtx); return call_count; }
    std::vector<Call> getCalls() const {
        if constexpr (empty_call) {
            std::size_t count;
            { std::lock_guard<std::mutex> lock(mtx); count = calls; }
            return std::vector<Call>(count);
        } else if constexpr (can_record) {
            std::lock_guard<std::mutex> lock(mtx);
            return calls;
        } else return {}; // Move-only arguments always use count-only mode.
    }
    template <typename... Values> bool calledWith(const Values&... values) const {
        static_assert(sizeof...(Values) == sizeof...(Args), "calledWith requires one value per argument");
        std::lock_guard<std::mutex> lock(mtx);
        if constexpr (empty_call) return calls != 0;
        else {
            const auto expected = std::tie(values...);
            return std::any_of(calls.begin(), calls.end(), [&](const Call& call) { return call == expected; });
        }
    }
    void reserveCalls(std::size_t count) {
        std::lock_guard<std::mutex> lock(mtx);
        if (!record_calls) return;
        const auto reserved = std::min(count, history_limit);
        if constexpr (empty_call) {
            if (reserved > std::vector<Call>().max_size()) throw std::length_error("mock history too large");
        } else calls.reserve(reserved);
    }
    void setHistoryLimit(std::size_t count) {
        std::lock_guard<std::mutex> lock(mtx);
        history_limit = count;
        if constexpr (empty_call) calls = std::min(calls, count);
        else {
            while (calls.size() > count) calls.pop_back();
            if (calls.capacity() > count) calls.shrink_to_fit();
        }
    }
    void setRecordCalls(bool enabled) {
        if (enabled && !can_record) throw std::logic_error("Mock arguments are not copyable");
        std::lock_guard<std::mutex> lock(mtx);
        record_calls = enabled;
        if (!enabled) calls = decltype(calls){};
    }
    void reset(bool release_memory = false) {
        std::lock_guard<std::mutex> lock(mtx);
        call_count = 0;
        if constexpr (empty_call) calls = 0;
        else {
            calls.clear();
            if (release_memory) std::vector<Call>().swap(calls);
        }
    }
};
#define CHECK_CALLED(M) CHECK((M).timesCalled() > 0)
#define CHECK_CALLED_TIMES(M,N) CHECK_EQ((M).timesCalled(), (N))
#define CHECK_CALLED_WITH(M, ...) CHECK((M).calledWith(__VA_ARGS__))

// ---------- Assertion recording ----------
inline void write_output_text(std::string_view text) noexcept {
    try { append_output(tls_case_out, text); }
    catch (...) { output_failed().store(true, std::memory_order_relaxed); }
}
inline void write_long_output_line(std::string_view prefix, std::string_view body) {
    std::string message;
    try { message.reserve(prefix.size() + body.size() + 1); }
    catch (...) {
        ts_cout() << prefix << body << '\n';
        return;
    }
    message.append(prefix);
    message.append(body);
    message.push_back('\n');
    try { append_output(tls_case_out, message); }
    catch (...) { output_failed().store(true, std::memory_order_relaxed); }
}
inline void write_output_line(std::string_view prefix, std::string_view body) {
    char line[256];
    if (prefix.size() < sizeof(line) && body.size() < sizeof(line) - prefix.size()) {
        if (!prefix.empty()) std::memcpy(line, prefix.data(), prefix.size());
        if (!body.empty()) std::memcpy(line + prefix.size(), body.data(), body.size());
        const auto size = prefix.size() + body.size();
        line[size] = '\n';
        try { append_output(tls_case_out, {line, size + 1}); }
        catch (...) { output_failed().store(true, std::memory_order_relaxed); }
    } else {
        write_long_output_line(prefix, body);
    }
}
inline void write_assertion_line(std::string_view prefix, std::string_view body) {
    write_output_line(prefix, body);
}
// Keep each literal length known when copying the prefix into the line buffer.
template <std::size_t Plain, std::size_t Colored>
inline void write_colored_line(const char (&plain)[Plain], const char (&colored)[Colored], std::string_view body) {
    if (Color::instance().enabled) write_output_line({colored, Colored - 1}, body);
    else write_output_line({plain, Plain - 1}, body);
}
inline void record_check(bool ok, const char* file, int line, std::string_view expr, std::string_view note, bool fatal, bool quiet) {
    agg().checks.fetch_add(1, std::memory_order_relaxed);
    if (!ok) {
        // If a per-case fail counter is installed in TLS, increment it.
        if (::chtest::tls_case_fail_count) {
            ::chtest::tls_case_fail_count->fetch_add(1, std::memory_order_relaxed);
        }
        agg().failures.fetch_add(1, std::memory_order_relaxed);
        // atomic colored "FAIL" line
        write_colored_line("    FAIL: ", "\033[31m    FAIL: \033[0m", expr);
        // atomic dimmed location line
        ts_cout() << (Color::instance().enabled ? Color::instance().dim_code() : "")
                 << "          at " << file << ":" << line << "\n"
                 << (Color::instance().enabled ? Color::instance().reset_code() : "");
        if (!note.empty()) {
            write_colored_line("          note: ", "\033[33m          note: \033[0m", note);
        }
        if (fatal) throw AssertionFailure{};
    } else {
        if (!quiet) {
            write_colored_line("    OK  : ", "\033[32m    OK  : \033[0m", expr);
        }
    }
}


inline bool global_quiet = false;
inline bool& current_quiet() { return global_quiet; }
template <typename F> bool invoke_guarded(F&& fn, const char* description) {
    try { std::forward<F>(fn)(); return true; }
    catch (const AssertionFailure&) { return false; }
    catch (const std::exception& e) { record_check(false, __FILE__, __LINE__, description, e.what(), false, current_quiet()); }
    catch (...) { record_check(false, __FILE__, __LINE__, description, "non-std exception", false, current_quiet()); }
    return false;
}
enum class FailureMode { Check, Require, ThreadRequire };
template <typename Describe>
inline void record_failed_assertion(const char* file, int line, std::string_view expression,
                                    FailureMode mode, Describe&& describe, std::string_view note) {
    const bool thread_abort = mode == FailureMode::ThreadRequire && tls_case_abort;
    if (thread_abort) tls_case_abort->store(true, std::memory_order_relaxed);
    const bool fatal = mode != FailureMode::Check && !thread_abort;
    record_check(false, file, line, expression, note.empty() ? std::forward<Describe>(describe)() : std::string(note), fatal, current_quiet());
}
template <typename Describe>
inline void record_assertion(bool ok, const char* file, int line, const char* expression,
                             FailureMode mode, Describe&& describe, std::string_view note = {}) {
    if (!ok) record_failed_assertion(file, line, expression, mode, std::forward<Describe>(describe), note);
    else if (current_quiet()) record_check(true, file, line, {}, {}, false, true);
    else record_check(true, file, line, expression, {}, false, false);
}
// The expression and its plain success line share one literal.
#define CH_TEST_SUCCESS_LINE(TEXT) "    OK  : " TEXT "\n"
template <std::size_t N, typename Describe>
inline void record_literal_assertion(bool ok, const char* file, int line, const char (&plain)[N],
                                     FailureMode mode, Describe&& describe, std::string_view note = {}) {
    constexpr auto prefix_size = sizeof(CH_TEST_SUCCESS_LINE("")) - 2; // exclude newline and NUL
    static_assert(N >= prefix_size + 2, "missing assertion line suffix");
    const std::string_view expression(plain + prefix_size, N - prefix_size - 2);
    if (!ok) {
        record_failed_assertion(file, line, expression, mode, std::forward<Describe>(describe), note);
        return;
    }
    agg().checks.fetch_add(1, std::memory_order_relaxed);
    if (current_quiet()) return;
    if (Color::instance().enabled) write_output_line("\033[32m    OK  : \033[0m", expression);
    else write_output_text({plain, N - 1});
}
template <typename A, typename B> std::string binary_note(const A& a, const B& b) {
    if constexpr (is_direct_integer<A>::value && is_direct_integer<B>::value) {
        if (std::locale() == std::locale::classic()) {
            char buffer[4 + std::numeric_limits<A>::digits10 + 2 + 5 + std::numeric_limits<B>::digits10 + 2];
            std::memcpy(buffer, "lhs=", 4);
            auto* end = std::to_chars(buffer + 4, std::end(buffer), a).ptr;
            std::memcpy(end, " rhs=", 5);
            end = std::to_chars(end + 5, std::end(buffer), b).ptr;
            return {buffer, end};
        }
    }
    return "lhs=" + to_string_any(a) + " rhs=" + to_string_any(b);
}
template <typename A, typename B, typename Compare>
inline bool compare_values(const A& a, const B& b, Compare compare) {
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B>) {
        if constexpr (std::is_signed_v<A> && std::is_signed_v<B>) {
            return compare(static_cast<std::intmax_t>(a), static_cast<std::intmax_t>(b));
        } else {
            if constexpr (std::is_signed_v<A>) {
                if (a < 0) return compare(-1, 0);
            } else if constexpr (std::is_signed_v<B>) {
                if (b < 0) return compare(0, -1);
            }
            return compare(static_cast<std::uintmax_t>(a), static_cast<std::uintmax_t>(b));
        }
    } else return compare(a, b);
}
#define CH_TEST_BOOL(MODE, EXPR) do { if (::chtest::assertions_enabled()) { \
    const bool ch_test_ok = static_cast<bool>(EXPR); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE(#EXPR), ::chtest::FailureMode::MODE, [] { return std::string{}; }); \
} } while (false)
#define CHECK(EXPR) CH_TEST_BOOL(Check, EXPR)
#define REQUIRE(EXPR) CH_TEST_BOOL(Require, EXPR)
#define THREAD_REQUIRE(EXPR) CH_TEST_BOOL(ThreadRequire, EXPR)
#define CH_TEST_BINARY_MODE(MODE, OP, L, R) do { if (::chtest::assertions_enabled()) { \
    [&](const auto& ch_test_l, const auto& ch_test_r) { \
    const bool ch_test_ok = ::chtest::compare_values(ch_test_l, ch_test_r, [](const auto& ch_test_a, const auto& ch_test_b) { return ch_test_a OP ch_test_b; }); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE(#L " " #OP " " #R), ::chtest::FailureMode::MODE, \
        [&] { return ::chtest::binary_note(ch_test_l, ch_test_r); }); \
    }((L), (R)); \
} } while (false)
#define CHECK_EQ(L,R) CH_TEST_BINARY_MODE(Check, ==, L, R)
#define CHECK_NE(L,R) CH_TEST_BINARY_MODE(Check, !=, L, R)
#define CHECK_LT(L,R) CH_TEST_BINARY_MODE(Check, <, L, R)
#define CHECK_LE(L,R) CH_TEST_BINARY_MODE(Check, <=, L, R)
#define CHECK_GT(L,R) CH_TEST_BINARY_MODE(Check, >, L, R)
#define CHECK_GE(L,R) CH_TEST_BINARY_MODE(Check, >=, L, R)
#define REQUIRE_EQ(L,R) CH_TEST_BINARY_MODE(Require, ==, L, R)
#define REQUIRE_NE(L,R) CH_TEST_BINARY_MODE(Require, !=, L, R)
#define REQUIRE_LT(L,R) CH_TEST_BINARY_MODE(Require, <, L, R)
#define REQUIRE_LE(L,R) CH_TEST_BINARY_MODE(Require, <=, L, R)
#define REQUIRE_GT(L,R) CH_TEST_BINARY_MODE(Require, >, L, R)
#define REQUIRE_GE(L,R) CH_TEST_BINARY_MODE(Require, >=, L, R)
#define THREAD_REQUIRE_EQ(L,R) CH_TEST_BINARY_MODE(ThreadRequire, ==, L, R)
#define THREAD_REQUIRE_NE(L,R) CH_TEST_BINARY_MODE(ThreadRequire, !=, L, R)
#define THREAD_REQUIRE_LT(L,R) CH_TEST_BINARY_MODE(ThreadRequire, <, L, R)
#define THREAD_REQUIRE_LE(L,R) CH_TEST_BINARY_MODE(ThreadRequire, <=, L, R)
#define THREAD_REQUIRE_GT(L,R) CH_TEST_BINARY_MODE(ThreadRequire, >, L, R)
#define THREAD_REQUIRE_GE(L,R) CH_TEST_BINARY_MODE(ThreadRequire, >=, L, R)

inline bool absolute_difference_within(long double left, long double right, long double tolerance) {
    if ((left < 0) != (right < 0)) {
        const auto large = std::max(std::fabs(left), std::fabs(right));
        const auto small = std::min(std::fabs(left), std::fabs(right));
        // Avoid overflow and keep the result independent of operand order.
        return large <= tolerance && small <= tolerance - large;
    }
    return std::fabs(left - right) <= tolerance;
}
template <typename A, typename B>
inline bool approx_near_abs(const A& a, const B& b, long double tolerance) {
    if (!(tolerance >= 0) || !std::isfinite(tolerance)) return false;
    const long double left = static_cast<long double>(a), right = static_cast<long double>(b);
    if (left == right) return true;
    return std::isfinite(left) && std::isfinite(right) && absolute_difference_within(left, right, tolerance);
}
template <typename A, typename B>
inline bool approx_compare_rel_abs(const A& a, const B& b, long double relative, long double absolute) {
    if (!(relative >= 0) || !(absolute >= 0) || !std::isfinite(relative) || !std::isfinite(absolute)) return false;
    const long double left = static_cast<long double>(a), right = static_cast<long double>(b);
    if (left == right) return true;
    if (!std::isfinite(left) || !std::isfinite(right)) return false;
    const long double left_magnitude = std::fabs(left), right_magnitude = std::fabs(right);
    const long double magnitude = std::max(left_magnitude, right_magnitude);
    if ((left < 0) != (right < 0)) {
        // Never form an overflowing difference, even as an intermediate.
        return absolute_difference_within(left, right, absolute) ||
               left_magnitude / magnitude + right_magnitude / magnitude <= relative;
    }
    const long double difference = std::fabs(left - right);
    return difference <= absolute || difference / magnitude <= relative;
}
#define CH_TEST_NEAR_MODE(MODE, L, R, TOL) do { if (::chtest::assertions_enabled()) { \
    [&](const auto& ch_test_l, const auto& ch_test_r, long double ch_test_tol) { \
    const bool ch_test_ok = ::chtest::approx_near_abs(ch_test_l, ch_test_r, ch_test_tol); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE("NEAR(" #L ", " #R ")"), ::chtest::FailureMode::MODE, \
        [&] { return ::chtest::binary_note(ch_test_l, ch_test_r) + " tolerance=" + ::chtest::to_string_any(ch_test_tol); }); \
    }((L), (R), (TOL)); \
} } while (false)
#define CHECK_NEAR(L,R,TOL) CH_TEST_NEAR_MODE(Check, L, R, TOL)
#define REQUIRE_NEAR(L,R,TOL) CH_TEST_NEAR_MODE(Require, L, R, TOL)
#define THREAD_REQUIRE_NEAR(L,R,TOL) CH_TEST_NEAR_MODE(ThreadRequire, L, R, TOL)
#define CH_TEST_APPROX_MODE(MODE, L, R, REL, ABS) do { if (::chtest::assertions_enabled()) { \
    [&](const auto& ch_test_l, const auto& ch_test_r, long double ch_test_rel, long double ch_test_abs) { \
    const bool ch_test_ok = ::chtest::approx_compare_rel_abs(ch_test_l, ch_test_r, ch_test_rel, ch_test_abs); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE("APPROX(" #L ", " #R ")"), ::chtest::FailureMode::MODE, \
        [&] { return ::chtest::binary_note(ch_test_l, ch_test_r) + " relative=" + ::chtest::to_string_any(ch_test_rel) + " absolute=" + ::chtest::to_string_any(ch_test_abs); }); \
    }((L), (R), (REL), (ABS)); \
} } while (false)
#define CHECK_APPROX(L,R,REL,ABS) CH_TEST_APPROX_MODE(Check, L, R, REL, ABS)
#define REQUIRE_APPROX(L,R,REL,ABS) CH_TEST_APPROX_MODE(Require, L, R, REL, ABS)
#define THREAD_REQUIRE_APPROX(L,R,REL,ABS) CH_TEST_APPROX_MODE(ThreadRequire, L, R, REL, ABS)
template <typename T> inline constexpr bool contiguous_sequence = false;
template <typename T, std::size_t N> inline constexpr bool contiguous_sequence<T[N]> = true;
template <typename T, std::size_t N> inline constexpr bool contiguous_sequence<std::array<T, N>> = true;
template <typename T, typename Alloc> inline constexpr bool contiguous_sequence<std::vector<T, Alloc>> = !std::is_same_v<T, bool>;
template <typename Char, typename Traits, typename Alloc>
inline constexpr bool contiguous_sequence<std::basic_string<Char, Traits, Alloc>> = true;
template <typename Char, typename Traits>
inline constexpr bool contiguous_sequence<std::basic_string_view<Char, Traits>> = true;
template <typename Element, typename E>
inline bool contains_mixed_integers(const Element* data, std::size_t size, E value) {
    if (!size) return false;
    if (compare_values(*data, value, std::equal_to<>{})) return true;
    if (size == 1 || compare_values(value, std::numeric_limits<Element>::min(), std::less<>{}) ||
                     compare_values(value, std::numeric_limits<Element>::max(), std::greater<>{})) return false;
    const auto needle = static_cast<Element>(value);
    // Independent comparisons let the compiler vectorize a block with one exit.
    constexpr std::size_t block = std::max<std::size_t>(1, 64 / sizeof(Element));
    std::size_t i = 0;
    for (; size - i >= block; i += block) {
        if constexpr (sizeof(Element) == sizeof(std::uint32_t)) {
            // A zero XOR identifies an exact match. Reducing at element width
            // avoids packing 32-bit comparison results into individual bytes.
            const auto bits = static_cast<std::uint32_t>(needle);
            auto min_xor = std::numeric_limits<std::uint32_t>::max();
            for (std::size_t j = 0; j < block; ++j) {
                const std::uint32_t diff = static_cast<std::uint32_t>(data[i + j]) ^ bits;
                min_xor = std::min(min_xor, diff);
            }
            if (min_xor == 0) return true;
        } else {
            bool found = false;
            for (std::size_t j = 0; j < block; ++j) found |= data[i + j] == needle;
            if (found) return true;
        }
    }
    return std::find(data + i, data + size, needle) != data + size;
}
template <typename C, typename E> inline bool contains_in(const C& c, const E& e) {
    using Reference = decltype(*std::begin(c));
    using Element = std::decay_t<Reference>;
    if constexpr (std::is_integral_v<Element> && std::is_integral_v<E> &&
                  std::is_signed_v<Element> != std::is_signed_v<E>) {
        if constexpr (contiguous_sequence<C> && !std::is_volatile_v<std::remove_reference_t<Reference>> &&
                      !std::is_volatile_v<E>)
            return contains_mixed_integers(std::data(c), std::size(c), e);
        return std::find_if(std::begin(c), std::end(c), [&](const auto& value) {
            return compare_values(value, e, std::equal_to<>{});
        }) != std::end(c);
    } else return std::find(std::begin(c), std::end(c), e) != std::end(c);
}
template <typename C> auto container_size_impl(const C& c, int) -> decltype(std::size(c)) { return std::size(c); }
template <typename C> auto container_size_impl(const C& c, long) { return std::distance(std::begin(c), std::end(c)); }
template <typename C> auto container_size(const C& c) { return container_size_impl(c, 0); }
template <typename T>
inline std::size_t equal_integer_prefix(const T* left, const T* right, std::size_t count) {
    // Bound the rescan needed to identify the exact position of a mismatch.
    constexpr std::size_t block = std::max<std::size_t>(1, 1024 / sizeof(T));
    std::size_t i = 0;
    while (count - i >= block && std::memcmp(left + i, right + i, block * sizeof(T)) == 0) i += block;
    const auto tail = count - i;
    if (tail < block && tail >= 16 && std::memcmp(left + i, right + i, tail * sizeof(T)) == 0) return count;
    while (i < count && left[i] == right[i]) ++i;
    return i;
}
template <typename L, typename R>
inline bool describe_sequence_mismatch(std::size_t index, const L& left, const R& right, std::string& note) {
    note = "mismatch at index " + std::to_string(index) + " " + binary_note(left, right);
    return false;
}
// Built-in integer comparisons have no side effects. Reduce a group of them
// together so the compiler can compare lanes in parallel, then locate the
// first differing element only in the group that failed.
template <typename L, typename R>
inline std::size_t equal_integer_prefix(const L* left, const R* right, std::size_t count) {
    const auto equal = [&](std::size_t i) { return compare_values(left[i], right[i], std::equal_to<>{}); };
    constexpr auto block = std::max<std::size_t>(1, 64 / std::max(sizeof(L), sizeof(R)));
    std::size_t i = 0;
    for (; count - i >= block; i += block) {
        bool match = true;
        for (std::size_t j = 0; j < block; ++j) match &= equal(i + j);
        if (!match) break;
    }
    while (i < count && equal(i)) ++i;
    return i;
}
template <typename L, typename R = L>
inline bool compare_integer_sequences(const L* left, std::size_t left_size, const R* right, std::size_t right_size,
                                      std::string& note) {
    const auto common = std::min(left_size, right_size);
    const auto index = equal_integer_prefix(left, right, common);
    if (index < common) return describe_sequence_mismatch(index, left[index], right[index], note);
    if (left_size == right_size) return true;
    note = "size mismatch at index " + std::to_string(index);
    return false;
}
template <typename T> constexpr bool byte_comparable_integer() {
    if constexpr (std::is_integral_v<T> && !std::is_volatile_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>)
        return std::has_unique_object_representations_v<T>;
    return false;
}
template <typename A, typename B> inline bool seq_equal_note(const A& a, const B& b, std::string& note) {
    if (!note.empty()) note.clear();
    auto left = std::begin(a), left_end = std::end(a);
    auto right = std::begin(b), right_end = std::end(b);
    using Value = std::remove_reference_t<decltype(*left)>;
    if constexpr (contiguous_sequence<A> && contiguous_sequence<B> && byte_comparable_integer<Value>() &&
                  byte_comparable_integer<std::remove_reference_t<decltype(*right)>>()) {
        const auto size = std::size(a);
        if (size <= 8 && size == std::size(b)) {
            for (std::size_t i = 0; i < size; ++i) {
                if (!compare_values(std::data(a)[i], std::data(b)[i], std::equal_to<>{}))
                    return describe_sequence_mismatch(i, std::data(a)[i], std::data(b)[i], note);
            }
            return true;
        }
        return compare_integer_sequences(std::data(a), size, std::data(b), std::size(b), note);
    } else {
        std::size_t index = 0;
        for (; left != left_end && right != right_end; ++left, ++right, ++index) {
            if (!compare_values(*left, *right, std::equal_to<>{}))
                return describe_sequence_mismatch(index, *left, *right, note);
        }
        if (left != left_end || right != right_end) {
            note = "size mismatch at index " + std::to_string(index);
            return false;
        }
        return true;
    }
}
#define CH_TEST_CONTAINS_MODE(MODE, C, E) do { if (::chtest::assertions_enabled()) { \
    [&](const auto& ch_test_c, const auto& ch_test_e) { \
    const bool ch_test_ok = ::chtest::contains_in(ch_test_c, ch_test_e); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE("CONTAINS(" #C ", " #E ")"), ::chtest::FailureMode::MODE, \
        [&] { return "needle=" + ::chtest::to_string_any(ch_test_e); }); \
    }((C), (E)); \
} } while (false)
#define CHECK_CONTAINS(C,E) CH_TEST_CONTAINS_MODE(Check, C, E)
#define REQUIRE_CONTAINS(C,E) CH_TEST_CONTAINS_MODE(Require, C, E)
#define THREAD_REQUIRE_CONTAINS(C,E) CH_TEST_CONTAINS_MODE(ThreadRequire, C, E)
#define CH_TEST_SIZE_MODE(MODE, C, N) do { if (::chtest::assertions_enabled()) { \
    [&](const auto& ch_test_c, const auto& ch_test_n) { const auto ch_test_size = ::chtest::container_size(ch_test_c); \
    const bool ch_test_ok = ::chtest::compare_values(ch_test_size, ch_test_n, std::equal_to<>{}); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE("SIZE(" #C ", " #N ")"), ::chtest::FailureMode::MODE, \
        [&] { return ::chtest::binary_note(ch_test_size, ch_test_n); }); \
    }((C), (N)); \
} } while (false)
#define CHECK_SIZE(C,N) CH_TEST_SIZE_MODE(Check, C, N)
#define REQUIRE_SIZE(C,N) CH_TEST_SIZE_MODE(Require, C, N)
#define THREAD_REQUIRE_SIZE(C,N) CH_TEST_SIZE_MODE(ThreadRequire, C, N)
#define CH_TEST_SEQ_MODE(MODE, A, B) do { if (::chtest::assertions_enabled()) { \
    [&](auto&& ch_test_a, auto&& ch_test_b) { std::string ch_test_note; \
    const bool ch_test_ok = ::chtest::seq_equal_note(ch_test_a, ch_test_b, ch_test_note); \
    ::chtest::record_literal_assertion(ch_test_ok, __FILE__, __LINE__, CH_TEST_SUCCESS_LINE("SEQ_EQ(" #A ", " #B ")"), ::chtest::FailureMode::MODE, \
        [&] { return std::move(ch_test_note); }); \
    }((A), (B)); \
} } while (false)
#define CHECK_SEQ_EQ(A,B) CH_TEST_SEQ_MODE(Check, A, B)
#define REQUIRE_SEQ_EQ(A,B) CH_TEST_SEQ_MODE(Require, A, B)
#define THREAD_REQUIRE_SEQ_EQ(A,B) CH_TEST_SEQ_MODE(ThreadRequire, A, B)
#define CH_TEST_EXCEPTION(MODE, EXPECTED, EXPR) do { if (::chtest::assertions_enabled()) { \
    bool ch_test_threw = false; \
    try { (void)(EXPR); } catch (const ::chtest::AssertionFailure&) { throw; } catch (...) { ch_test_threw = true; } \
    ::chtest::record_literal_assertion(ch_test_threw == (EXPECTED), __FILE__, __LINE__, CH_TEST_SUCCESS_LINE(#MODE " exception(" #EXPR ")"), \
        ::chtest::FailureMode::MODE, [] { return std::string{}; }); \
} } while (false)
#define CHECK_THROWS(EXPR) CH_TEST_EXCEPTION(Check, true, EXPR)
#define CHECK_NOTHROW(EXPR) CH_TEST_EXCEPTION(Check, false, EXPR)
#define REQUIRE_THROWS(EXPR) CH_TEST_EXCEPTION(Require, true, EXPR)
#define REQUIRE_NOTHROW(EXPR) CH_TEST_EXCEPTION(Require, false, EXPR)
#define THREAD_REQUIRE_THROWS(EXPR) CH_TEST_EXCEPTION(ThreadRequire, true, EXPR)
#define THREAD_REQUIRE_NOTHROW(EXPR) CH_TEST_EXCEPTION(ThreadRequire, false, EXPR)

// ---------- Output helpers ----------


inline void print_case_start(const std::string& name, int rep_idx, int rep_total) {
    const std::string_view prefix = Color::instance().enabled ? "\033[34mcase: \033[0m" : "case: ";
    if (rep_total <= 1) { write_output_line(prefix, name); return; }
    char suffix[12 + 2 * (std::numeric_limits<int>::digits10 + 2)] = "  (run ";
    auto* end = std::to_chars(suffix + 7, std::end(suffix), rep_idx + 1).ptr;
    *end++ = '/';
    end = std::to_chars(end, std::end(suffix), rep_total).ptr;
    *end++ = ')';
    ts_cout() << prefix << name << std::string_view(suffix, static_cast<std::size_t>(end - suffix)) << '\n';
}
inline void print_subcase_start(const std::string& name) {
    write_colored_line("  subcase: ", "\033[2m  subcase: \033[0m", name);
}
inline void print_timing_rows(const std::vector<std::pair<std::string, double>>& rows) {
    for (const auto& row : rows) ts_cout() << "  " << row.first << " : " << row.second << " ms\n";
}
inline void print_summary(count_type cases, count_type subcases, count_type checks, count_type fails, double ms) {
    write_output_text("\n");
    {
        auto row = ts_cout();
        row << (Color::instance().enabled ? "\033[34m[chtest] \033[0m" : "[chtest] ")
            << "cases=" << cases << " subcases=" << subcases << " checks=" << checks
            << " failures=" << fails << " time=" << std::fixed << std::setprecision(2) << ms << "ms";
        struct Counter { std::string_view label; const std::atomic<count_type>& value; };
        const auto& totals = agg();
        const Counter counters[] = {
            {" skipped=", totals.skipped}, {" failed_cases=", totals.failed_cases},
            {" retried_failures=", totals.retried_failures}, {" timeouts=", totals.timeouts},
            {" retries=", totals.retries}
        };
        for (const auto& counter : counters) row << counter.label << counter.value.load();
        row << "\n";
    }
    if (fails == 0) {
        write_output_text(Color::instance().enabled ? "\033[32mALL PASSED\n\033[0m" : "ALL PASSED\n");
    } else {
        write_output_text(Color::instance().enabled ? "\033[31mSOME FAILED\n\033[0m" : "SOME FAILED\n");
    }

    if (!agg().case_times.empty()) write_output_text(Color::instance().enabled ? "\033[34m[case timings]\n\033[0m" : "[case timings]\n");
    print_timing_rows(agg().case_times.to_vector());

    if (!agg().subcase_times.empty()) write_output_text(Color::instance().enabled ? "\033[34m[subcase timings]\n\033[0m" : "[subcase timings]\n");
    print_timing_rows(agg().subcase_times.to_vector());
    if (!agg().slow_case_info.empty()) {
        write_output_text(Color::instance().enabled ? "\033[33m[slow cases] (threshold set)\n\033[0m" : "[slow cases] (threshold set)\n");
        print_timing_rows(agg().slow_case_info.to_vector());
    }
}

// ---------- Macros (IMPL + unique names) ----------

// TEST_CASE
#define TEST_CASE_IMPL(NAME, CH_TEST_FN, CH_TEST_REG) \
static void CH_TEST_FN(); \
static ::chtest::TestRegistrar CH_TEST_REG{ NAME, CH_TEST_FN, false }; \
static void CH_TEST_FN()

#define TEST_CASE(NAME) \
TEST_CASE_IMPL(NAME, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG))

// TEST_CASE with tags: usage TEST_CASE_TAG("name", {"fast","io"})
#define TEST_CASE_TAG_IMPL(NAME, CH_TEST_FN, CH_TEST_REG, ...) \
static void CH_TEST_FN(); \
static ::chtest::TestRegistrar CH_TEST_REG{ NAME, CH_TEST_FN, false, std::vector<std::string> __VA_ARGS__ }; \
static void CH_TEST_FN()

#define TEST_CASE_TAG(NAME, ...) \
TEST_CASE_TAG_IMPL(NAME, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG), __VA_ARGS__)

// TEST_F
#define TEST_F_IMPL(FIXTURE, NAME, CH_TEST_CLASS, CH_TEST_REG) \
struct CH_TEST_CLASS : public FIXTURE { \
    static void Run() { CH_TEST_CLASS inst; inst.setUp(); try { inst.body(); } catch(...) { \
        ::chtest::invoke_guarded([&] { inst.tearDown(); }, "exception in fixture tearDown"); throw; \
    } inst.tearDown(); } \
    void body(); \
}; \
static ::chtest::TestRegistrar CH_TEST_REG{ NAME, &CH_TEST_CLASS::Run, true }; \
void CH_TEST_CLASS::body()

#define TEST_F(FIXTURE, NAME) \
TEST_F_IMPL(FIXTURE, NAME, CH_TEST_UNIQUE_NAME(CH_TEST_CLASS), CH_TEST_UNIQUE_NAME(CH_TEST_REG))


// Source location distinguishes sibling subcases with the same display name.
#define CH_TEST_SUBCASE_IMPL(NAME, ID) \
    if (::chtest::ScopedSubcaseFlag ID{(NAME), __FILE__, __LINE__}; ID.active)
#define SUBCASE(NAME) CH_TEST_SUBCASE_IMPL(NAME, CH_TEST_UNIQUE_NAME(ch_test_subcase_))

// Append the complete suffix together so a long base name only grows once.
inline std::string parameter_case_name(std::string name, std::size_t index) {
    char suffix[8 + std::numeric_limits<std::size_t>::digits10 + 2] = " [param ";
    auto* end = std::to_chars(suffix + 8, std::end(suffix) - 1, index).ptr;
    *end++ = ']';
    name.append(suffix, static_cast<std::size_t>(end - suffix));
    return name;
}

// One immutable snapshot is shared by all parameter cases: O(N) storage.
#define TEST_CASE_PARAM_IMPL(NAME, PARAMS, FN, REG) \
template <typename T> static void FN(const T& param); \
static bool REG = [] { \
    const auto values = std::make_shared<const std::decay_t<decltype(PARAMS)>>(PARAMS); \
    using Elem = typename std::decay_t<decltype(PARAMS)>::value_type; \
    for (std::size_t i = 0; i < values->size(); ++i) { \
        ::chtest::registry().push_back({ \
            ::chtest::parameter_case_name(std::string(NAME), i), \
            [values, i] { FN<Elem>((*values)[i]); }, {}, false, {}, 0, 0, nullptr \
        }); \
    } \
    return true; \
}(); \
template <typename T> static void FN(const T& param)
#define TEST_CASE_PARAM(NAME, PARAMS) \
TEST_CASE_PARAM_IMPL(NAME, PARAMS, CH_TEST_UNIQUE_NAME(CH_TEST_FN), CH_TEST_UNIQUE_NAME(CH_TEST_REG))


// ---------- CLI parsing ----------
inline const char* help_text() {
    return "Options:\n"
        "  --test <pattern>      case-insensitive case name substring\n"
        "  --list / --cases       list filtered cases without running hooks\n"
        "  --repeat N             repeat the suite (N >= 1)\n"
        "  --shuffle <seed>       shuffle within priority groups\n"
        "  --threads N            at most N concurrent cases (N >= 1)\n"
        "  --retries N            retry failed cases up to N times\n"
        "  --timeout <ms>         cooperative deadline for each case attempt\n"
        "  --slow-threshold <ms>  report slow cases\n"
        "  --quiet                suppress successful checks and case banners\n"
        "  --no-color             disable ANSI colors\n"
        "  --no-buffer            emit output immediately\n"
        "  --buffer-limit <bytes> maximum buffered bytes per case (default 65536)\n"
        "  --timings              collect and print individual timings\n"
        "  --tag / --tag-any <tags...>  require any listed tag\n"
        "  --tag-all <tags...>     require all listed tags\n"
        "  --not-tag <tags...>     exclude any listed tag\n"
        "  --no-tag               select only untagged tests\n"
        "  --help / -h            show help\n";
}
[[noreturn]] inline void throw_option_error(std::string_view reason, std::string_view option,
                                          std::optional<std::string_view> value = {}) {
    std::string text(reason);
    text.append(option);
    if (value) { text.append(": "); text.append(*value); }
    throw std::invalid_argument(text);
}
inline Config parse_args(int argc, char** argv) {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        auto next = [&]() -> std::string_view {
            if (i + 1 >= argc || (argv[i + 1][0] == '-' && argv[i + 1][1] == '-'))
                throw_option_error("missing value for ", option);
            return argv[++i];
        };
        auto number = [&](auto& destination, bool positive = false) {
            auto value = next();
            using Value = std::decay_t<decltype(destination)>;
            Value parsed{};
            const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
                parsed < 0 || (positive && parsed == 0))
                throw_option_error("invalid value for ", option, value);
            destination = parsed;
        };
        auto tags = [&](std::vector<std::string>& destination, Config::TagMode mode) {
            const auto before = destination.size();
            while (i + 1 < argc && argv[i + 1][0] != '-') destination.emplace_back(argv[++i]);
            if (before == destination.size()) throw_option_error("missing tags for ", option);
            cfg.tag_mode = mode;
            cfg.tags.assign(destination.begin(), destination.end());
        };
        if (option == "--help" || option == "-h") cfg.help = true;
        else if (option == "--list") cfg.list_all = true;
        else if (option == "--cases") cfg.list_cases = true;
        else if (option == "--test") cfg.pattern = next();
        else if (option == "--repeat") number(cfg.repeat, true);
        else if (option == "--threads") number(cfg.threads, true);
        else if (option == "--retries") number(cfg.default_retries);
        else if (option == "--timeout") number(cfg.timeout_ms);
        else if (option == "--slow-threshold") number(cfg.slow_ms);
        else if (option == "--buffer-limit") number(cfg.buffer_limit, true);
        else if (option == "--shuffle") { number(cfg.seed); cfg.shuffle = true; }
        else if (option == "--quiet") cfg.quiet = true;
        else if (option == "--no-color") cfg.no_color = true;
        else if (option == "--no-buffer") cfg.no_buffer = true;
        else if (option == "--timings") cfg.timings = true;
        else if (option == "--tag" || option == "--tag-any") tags(cfg.any_tags, Config::TagMode::Any);
        else if (option == "--tag-all") tags(cfg.all_tags, Config::TagMode::All);
        else if (option == "--not-tag") tags(cfg.excluded_tags, Config::TagMode::NotAny);
        else if (option == "--no-tag") { cfg.untagged_only = true; cfg.tag_mode = Config::TagMode::NoTag; }
        else throw_option_error("unknown option: ", option);
    }
    return cfg;
}

inline void reset_aggregates() {
    auto& a = agg();
    a.cases = 0; a.subcases = 0; a.checks = 0; a.failures = 0;
    a.timeouts = 0; a.retries = 0; a.slow_cases = 0;
    a.skipped = 0; a.failed_cases = 0; a.retried_failures = 0;
    a.case_times.clear(true); a.subcase_times.clear(true); a.slow_case_info.clear(true);
}

// A worker reuses its watchdog across attempts and cases. Arming, expiration and
// disarming share one mutex, so a finished deadline can never abort the next case.
// Tests and hooks stay on their case worker; the watchdog only sets the flag.
class AttemptDeadline {
    std::mutex mutex;
    std::condition_variable cv;
    bool stopped = false, armed = false, expired = false;
    using Clock = std::chrono::steady_clock;
    Clock::time_point wake_at = Clock::time_point::max();
    std::chrono::steady_clock::time_point deadline;
    std::atomic<bool>* abort = nullptr;
    // Declared last: all state exists before the thread can observe it.
    std::thread watchdog;
    void expire() {
        expired = true;
        abort->store(true, std::memory_order_relaxed);
        armed = false;
    }
    void watch() {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopped) {
            if (!armed) {
                wake_at = Clock::time_point::max();
                cv.wait(lock);
            } else if (Clock::now() >= deadline) {
                expire();
            } else {
                // wait_until may read its argument after releasing the mutex.
                const auto until = deadline;
                wake_at = until;
                cv.wait_until(lock, until);
            }
        }
    }
public:
    AttemptDeadline() = default;
    AttemptDeadline(int milliseconds, std::atomic<bool>& flag) { start(milliseconds, flag); }
    void start(int milliseconds, std::atomic<bool>& flag) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto now = Clock::now();
            if (armed && now >= deadline) expire();
            if (milliseconds > 0 && !watchdog.joinable()) watchdog = std::thread([this] { watch(); });
            expired = false;
            armed = milliseconds > 0;
            abort = armed ? &flag : nullptr;
            deadline = now + std::chrono::milliseconds(milliseconds);
            // A canceled or postponed timer can sleep until its original wake.
            // Only an earlier deadline needs to interrupt the watchdog.
            if (armed && deadline < wake_at) {
                wake_at = deadline;
                cv.notify_one();
            }
        }
    }
    bool finish() {
        std::lock_guard<std::mutex> lock(mutex);
        if (armed && Clock::now() >= deadline) expire();
        armed = false;
        abort = nullptr;
        return expired;
    }
    ~AttemptDeadline() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (armed && Clock::now() >= deadline) expire();
            stopped = true;
        }
        cv.notify_one();
        if (watchdog.joinable()) watchdog.join();
    }
};
inline double elapsed_ms(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
// Case signals and the per-case output buffer share one allocation, which is
// recycled per worker thread between cases.
struct CaseStorage {
    PerCaseBuffer output;
    std::atomic<bool> abort{false};
    std::atomic<count_type> failures{0};
};
// One storage per worker thread is recycled between cases: repeated short cases
// then allocate nothing, and the case output buffer keeps its capacity. A storage
// is only taken back when nothing else refers to it (a live collector or a child
// thread that inherited the case context), so reuse never races a straggler.
inline std::shared_ptr<CaseStorage>& recycled_case_storage() {
    static thread_local std::shared_ptr<CaseStorage> spare;
    return spare;
}
// Context snapshots may keep case storage alive after an invocation. The timer
// belongs to the worker separately, so snapshots cannot retain idle OS threads.
inline std::unique_ptr<AttemptDeadline>& worker_deadline() {
    static thread_local std::unique_ptr<AttemptDeadline> timer;
    return timer;
}
inline void execute_case(TestCase& test, const Config& cfg, int repeat_index) {
    // Aliasing shared_ptrs retain the same thread-safe lifetimes with one
    // allocation for the case's signals and output storage.
    auto storage = std::move(recycled_case_storage());
    if (!storage) storage = std::make_shared<CaseStorage>();
    // The buffer is only reachable from here on, but child threads may have
    // unlocked it earlier, so reset the latch under its mutex.
    {
        std::lock_guard<std::mutex> lock(storage->output.mtx);
        storage->output.closed = false;
    }
    struct Recycle {
        std::shared_ptr<CaseStorage>& storage;
        ~Recycle() {
            if (storage.use_count() == 1) recycled_case_storage() = std::move(storage);
        }
    } recycle{storage};
    // Restore the caller's aliases before testing whether storage is exclusive.
    auto& routing = route();
    ContextRestore restore{CaseContext{std::move(routing)}};
    std::optional<case_output_collector> collector;
    if (!cfg.no_buffer) collector.emplace(std::shared_ptr<PerCaseBuffer>(storage, &storage->output), cfg.buffer_limit);
    auto* abort = &storage->abort;
    auto* failures = &storage->failures;
    tls_case_abort_keep = std::shared_ptr<std::atomic<bool>>(storage, abort);
    tls_case_abort = abort;
    tls_case_fail_count_keep = std::shared_ptr<std::atomic<count_type>>(storage, failures);
    tls_case_fail_count = failures;
    // The attempt initializes routing before setup. A predicate or a case
    // banner can invoke user code earlier and must see a clean route too.
    if (test.skip_if || !cfg.quiet) routing = RouteState{};
    if (test.skip_if) {
        bool skip = false;
        if (!invoke_guarded([&] { skip = test.skip_if(); }, "exception in skip predicate")) {
            agg().cases.fetch_add(1, std::memory_order_relaxed);
            agg().failed_cases.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (skip) {
            agg().skipped.fetch_add(1, std::memory_order_relaxed);
            if (!cfg.quiet) write_output_line("skipping case at runtime: ", test.name);
            return;
        }
    }
    const bool measure_case = cfg.timings || cfg.slow_ms > 0;
    const auto start = measure_case ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!cfg.quiet) print_case_start(test.name, repeat_index, cfg.repeat);
    const int retries = test.retries > 0 ? test.retries : cfg.default_retries;
    for (int attempt = 0; ; ++attempt) {
        abort->store(false, std::memory_order_relaxed);
        failures->store(0, std::memory_order_relaxed);
        if (!test.subcases.empty()) test.subcases.clear();
        SubcaseIndex subcase_index;
        // Disarm on exceptional exits too, before the case's signals are released.
        struct FinishDeadline {
            AttemptDeadline* value = nullptr;
            ~FinishDeadline() { if (value) value->finish(); }
        } deadline;
        if (cfg.timeout_ms > 0) {
            auto& timer = worker_deadline();
            if (!timer) timer = std::make_unique<AttemptDeadline>();
            deadline.value = timer.get();
            deadline.value->start(cfg.timeout_ms, *abort);
        }
        routing = RouteState{};
        routing.mode = SubcaseMode::Discovery;
        routing.current_case = &test;
        routing.discovery_index = &subcase_index;
        auto* env = global_env();
        const bool setup_ok = !env || invoke_guarded([&] { env->setUp(); }, "exception in environment setUp");
        if (setup_ok) {
            // The outer guard guarantees environment cleanup even if routing or
            // timing allocation fails. Each user execution has its own guard.
            invoke_guarded([&] {
                const bool discovered = invoke_guarded(test.fn, "uncaught exception in case discovery");
                if (discovered && !test.subcases.empty() && !abort->load(std::memory_order_relaxed)) {
                    // One buffer serves every replay, so only its elements are
                    // copied: nested discovery can still reallocate the case's
                    // own vector while this path must stay stable.
                    std::vector<SubcaseId> active_path;
                    for (std::size_t i = 0; i < test.subcases.size(); ++i) {
                        if (abort->load(std::memory_order_relaxed)) break;
                        active_path = test.subcases[i].path;
                        const auto& name = active_path.back().name;
                        if (!cfg.quiet) print_subcase_start(name);
                        agg().subcases.fetch_add(1, std::memory_order_relaxed);
                        routing.mode = SubcaseMode::Active;
                        routing.active_path = &active_path;
                        routing.active_name = name.c_str();
                        routing.path.clear();
                        routing.entered_depth = 0;
                        routing.in_subcase = false;
                        const auto subcase_start = cfg.timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                        invoke_guarded(test.fn, "uncaught exception in subcase");
                        routing.active_path = nullptr;
                        routing.active_name = nullptr;
                        if (cfg.timings) agg().subcase_times.push_back({test.name + " :: " + name, elapsed_ms(subcase_start)});
                    }
                }
            }, "exception while executing case");
            if (env) {
                routing = RouteState{};
                routing.mode = SubcaseMode::Discovery; // hook assertions are recorded once per attempt
                invoke_guarded([&] { env->tearDown(); }, "exception in environment tearDown");
            }
        }
        routing = RouteState{};
        if (deadline.value && std::exchange(deadline.value, nullptr)->finish()) {
            record_check(false, __FILE__, __LINE__, "case timeout: " + test.name,
                         "exceeded " + std::to_string(cfg.timeout_ms) + "ms (cooperative deadline)", false, cfg.quiet);
            agg().timeouts.fetch_add(1, std::memory_order_relaxed);
        }
        const auto count = failures->load(std::memory_order_relaxed);
        if (count == 0 || attempt >= retries) break;
        agg().failures.fetch_sub(count, std::memory_order_relaxed);
        agg().retried_failures.fetch_add(count, std::memory_order_relaxed);
        agg().retries.fetch_add(1, std::memory_order_relaxed);
        if (!cfg.quiet) ts_cout() << "  retrying case: " << test.name << " (retry " << attempt + 1 << ")\n";
    }
    if (failures->load(std::memory_order_relaxed) > 0) agg().failed_cases.fetch_add(1, std::memory_order_relaxed);
    const double duration = measure_case ? elapsed_ms(start) : 0;
    if (cfg.slow_ms > 0 && duration > cfg.slow_ms) {
        agg().slow_cases.fetch_add(1, std::memory_order_relaxed);
        ts_cout() << "  SLOW: case '" << test.name << "' took " << duration << " ms\n";
        if (cfg.timings) agg().slow_case_info.push_back({test.name, duration});
    }
    if (cfg.timings) agg().case_times.push_back({test.name, duration});
    // Discovered paths belong to this invocation, not the permanent registry.
    if (test.subcases.capacity()) std::vector<Subcase>().swap(test.subcases);
    agg().cases.fetch_add(1, std::memory_order_relaxed);
}

// ---------- Runner ----------
// Fold bytes once using the current C locale, then use a Horspool skip table.
// Names need no temporary lowercase copies, and a failed window can skip several
// bytes. Rebuilding per run preserves locale changes between runs.
class FoldedNameFilter {
    static constexpr std::size_t alphabet_size = std::numeric_limits<unsigned char>::max() + std::size_t{1};
    std::array<unsigned char, alphabet_size> folded_;
    std::array<std::size_t, alphabet_size> skip_;
    std::string pattern_;
    std::size_t mismatch_skip_ = 1;
public:
    explicit FoldedNameFilter(std::string_view pattern) : pattern_(pattern) {
        if (pattern_.empty()) return;
        for (std::size_t i = 0; i < alphabet_size; ++i)
            folded_[i] = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(i)));
        for (auto& ch : pattern_) ch = static_cast<char>(folded_[static_cast<unsigned char>(ch)]);
        skip_.fill(pattern_.size());
        for (std::size_t i = 0; i + 1 < pattern_.size(); ++i)
            skip_[static_cast<unsigned char>(pattern_[i])] = pattern_.size() - i - 1;
        const auto tail = static_cast<unsigned char>(pattern_.back());
        mismatch_skip_ = skip_[tail];
        skip_[tail] = 0;
        // Lowercase bytes map to themselves, so their entries stay valid in place.
        for (std::size_t i = 0; i < alphabet_size; ++i) skip_[i] = skip_[folded_[i]];
    }
private:
    template <bool RegistryScan, typename Pattern>
    bool matches_pattern(std::string_view name, const Pattern& pattern) const {
        if (pattern.empty()) return true;
        if (name.size() < pattern.size()) return false;
        const auto last = pattern.size() - 1;
        const auto end = name.size() - pattern.size();
        for (std::size_t offset = 0; ;) {
            const auto tail = static_cast<unsigned char>(name[offset + last]);
            auto step = skip_[tail];
            if (step == 0) {
                std::size_t remaining = last;
                while (remaining && folded_[static_cast<unsigned char>(name[offset + remaining - 1])] ==
                                    static_cast<unsigned char>(pattern[remaining - 1])) --remaining;
                if (!remaining) return true;
                step = mismatch_skip_;
            } else if constexpr (RegistryScan) {
                // Registry names can share long runs of the same absent byte.
                // Each such window has the same known skip distance.
                if (step == pattern.size()) {
                    do {
                        if (step > end - offset) return false;
                        offset += step;
                    } while (static_cast<unsigned char>(name[offset + last]) == tail);
                    continue;
                }
            }
            if (step > end - offset) return false;
            offset += step;
        }
    }
public:
    bool matches(std::string_view name) const { return matches_pattern<false>(name, pattern_); }
    template <typename Visit>
    void for_each_match(const std::vector<TestCase>& tests, Visit visit) const {
        // Decode the owning string's data and length once for the registry scan.
        const std::string_view pattern(pattern_);
        if (pattern.size() == 1) {
            const auto accepts = [&](unsigned char ch) { return skip_[ch] == 0; };
            for (std::size_t i = 0; i < tests.size(); ++i) {
                const auto& name = tests[i].name;
                if (std::any_of(name.begin(), name.end(), accepts)) visit(i);
            }
            return;
        }
        for (std::size_t i = 0; i < tests.size(); ++i)
            if (matches_pattern<true>(tests[i].name, pattern)) visit(i);
    }
};
inline std::vector<std::size_t> select_case_indices(const std::vector<TestCase>& tests, const Config& cfg) {
    std::vector<std::size_t> indices;
    if (cfg.pattern.empty() && !cfg.untagged_only && cfg.any_tags.empty() &&
        cfg.all_tags.empty() && cfg.excluded_tags.empty()) indices.reserve(tests.size());
    const FoldedNameFilter name_filter(cfg.pattern);
    name_filter.for_each_match(tests, [&](std::size_t i) {
        const auto& test = tests[i];
        const auto has_tag = [&](const std::string& tag) { return std::find(test.tags.begin(), test.tags.end(), tag) != test.tags.end(); };
        if (cfg.untagged_only && !test.tags.empty()) return;
        if (!cfg.any_tags.empty() && std::none_of(cfg.any_tags.begin(), cfg.any_tags.end(), has_tag)) return;
        if (!std::all_of(cfg.all_tags.begin(), cfg.all_tags.end(), has_tag)) return;
        if (std::any_of(cfg.excluded_tags.begin(), cfg.excluded_tags.end(), has_tag)) return;
        indices.push_back(i);
    });
    return indices;
}
inline int run(int argc, char** argv) {
    // Global registry/configuration permit one run at a time; never deadlock a
    // nested invocation from a test or an output sink.
    static std::mutex run_mutex;
    std::unique_lock<std::mutex> running(run_mutex, std::try_to_lock);
    if (!running.owns_lock()) return 2;
    reset_aggregates();
    output_failed().store(false, std::memory_order_relaxed);
    Config cfg;
    try { cfg = parse_args(argc, argv); }
    catch (const std::exception& e) { ts_cout() << "[chtest] " << e.what() << "\nUse --help for options.\n"; return 2; }
    if (cfg.help) { write_output_text(help_text()); return output_failed() ? 1 : 0; }
    Color::instance().set_enabled(!cfg.no_color);
    current_quiet() = cfg.quiet;
    auto& tests = registry();
    auto indices = select_case_indices(tests, cfg);
    if (cfg.shuffle) { std::mt19937 rng(cfg.seed); std::shuffle(indices.begin(), indices.end(), rng); }
    const auto priority_order = [&](auto a, auto b) { return tests[a].priority > tests[b].priority; };
    if (!std::is_sorted(indices.begin(), indices.end(), priority_order))
        std::stable_sort(indices.begin(), indices.end(), priority_order);
    if (cfg.list_all || cfg.list_cases) {
        write_output_text("[cases]\n");
        char local[256];
        std::unique_ptr<char[]> long_line;
        std::size_t capacity = 0;
        for (const auto index : indices) {
            const auto& name = tests[index].name;
            const auto size = name.size() + 3; // two spaces and a newline
            char* line = local;
            if (name.size() > sizeof(local) - 3) {
                // Stream an oversized name without retaining it for later rows.
                if (name.size() >= direct_message_threshold - 3) {
                    write_long_output_line("  ", name);
                    continue;
                }
                if (capacity < size) {
                    const auto next = std::max(size, std::min(direct_message_threshold, capacity * 2));
                    try { long_line.reset(new char[next]); }
                    catch (...) { write_long_output_line("  ", name); continue; }
                    capacity = next;
                }
                line = long_line.get();
            }
            std::memcpy(line, "  ", 2);
            std::memcpy(line + 2, name.data(), name.size());
            line[size - 1] = '\n';
            write_output_text({line, size});
        }
        return output_failed() ? 1 : 0;
    }
    const auto start = std::chrono::steady_clock::now();
    for (int repeat = 0; repeat < cfg.repeat; ++repeat) {
        auto worker = [&, repeat](std::size_t index) {
            invoke_guarded([&] { execute_case(tests[index], cfg, repeat); }, "internal case execution error");
        };
        const auto count = std::min(indices.size(), static_cast<std::size_t>(cfg.threads));
        if (count <= 1) { for (const auto index : indices) worker(index); }
        else {
            std::atomic<std::size_t> next{0};
            auto consume = [&next, worker, order = indices.data(), size = indices.size()] {
                for (;;) {
                    const auto position = next.fetch_add(1, std::memory_order_relaxed);
                    if (position >= size) break;
                    worker(order[position]);
                }
            };
            std::vector<std::thread> workers;
            // Joining on partial thread-creation failure avoids std::terminate.
            struct Join { std::vector<std::thread>& threads; ~Join() { for (auto& thread : threads) if (thread.joinable()) thread.join(); } } join{workers};
            try {
                workers.reserve(count - 1);
                for (std::size_t i = 1; i < count; ++i) workers.emplace_back(consume);
            } catch (const std::exception& e) {
                record_check(false, __FILE__, __LINE__, "could not start all workers", e.what(), false, cfg.quiet);
            }
            consume(); // the calling thread is one of the bounded workers
        }
    }
    print_summary(agg().cases, agg().subcases, agg().checks, agg().failures, elapsed_ms(start));
    // Worker threads released their recycled storage at exit; the calling thread
    // releases the last one here, so a finished run retains no case storage.
    recycled_case_storage().reset();
    worker_deadline().reset();
    if (cfg.no_buffer) {
        try {
            std::cout.flush();
            if (!std::cout) output_failed().store(true, std::memory_order_relaxed);
        } catch (...) { output_failed().store(true, std::memory_order_relaxed); }
    }
    return agg().failures == 0 && !output_failed() ? 0 : 1;
}

} // namespace chtest

// ---------- Optional main ----------
#ifdef CH_TEST_MAIN
int main(int argc, char** argv) {
    return ::chtest::run(argc, argv);
}
#endif

#endif // CH_TEST_HPP
