// Tiny binary serializer for savestates and graphics captures. The same
// state_io(io, ...) function is written once and instantiated with a Writer or a
// Reader, so saving and loading can't drift apart. Plain-data members go through
// pod()/raw(); containers through vec()/str()/map helpers.
#pragma once
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

struct Writer {
    static constexpr bool writing = true;
    std::FILE* f;
    bool ok = true;
    void raw(const void* p, size_t n) { if (n && std::fwrite(p, 1, n, f) != n) ok = false; }
    template <class T> void pod(const T& v) {
        static_assert(std::is_trivially_copyable<T>::value, "pod() needs plain data");
        raw(&v, sizeof v);
    }
    void count(size_t n) { uint32_t c = (uint32_t)n; pod(c); }
    template <class T, class A> void vec(const std::vector<T, A>& v) { count(v.size()); if (!v.empty()) raw(v.data(), v.size() * sizeof(T)); }
    void str(const std::string& s) { count(s.size()); raw(s.data(), s.size()); }
};

struct Reader {
    static constexpr bool writing = false;
    std::FILE* f;
    bool ok = true;
    void raw(void* p, size_t n) { if (n && std::fread(p, 1, n, f) != n) ok = false; }
    template <class T> void pod(T& v) {
        static_assert(std::is_trivially_copyable<T>::value, "pod() needs plain data");
        raw(&v, sizeof v);
    }
    size_t count() { uint32_t c = 0; pod(c); if (!ok || c > (256u << 20)) { ok = false; return 0; } return c; }
    template <class T, class A> void vec(std::vector<T, A>& v) { size_t n = count(); v.resize(n); if (n) raw(v.data(), n * sizeof(T)); }
    void str(std::string& s) { size_t n = count(); s.resize(n); if (n) raw(&s[0], n); }
};

// A std::map whose keys are plain data; `value` serializes one mapped value.
template <class IO, class K, class V, class F> void io_map(IO& io, std::map<K, V>& m, F value) {
    if constexpr (IO::writing) {
        io.count(m.size());
        for (auto& [k, v] : m) { io.pod(k); value(v); }
    } else {
        size_t n = io.count();
        m.clear();
        for (size_t i = 0; i < n && io.ok; i++) { K k{}; io.pod(k); value(m[k]); }
    }
}
template <class IO, class K, class V> void io_map_pod(IO& io, std::map<K, V>& m) {
    io_map(io, m, [&](V& v) { io.pod(v); });
}
// A vector/deque of non-plain elements.
template <class IO, class C, class F> void io_seq(IO& io, C& c, F elem) {
    if constexpr (IO::writing) {
        io.count(c.size());
        for (auto& e : c) elem(e);
    } else {
        size_t n = io.count();
        c.clear();
        c.resize(n);
        for (auto& e : c) { if (!io.ok) break; elem(e); }
    }
}
