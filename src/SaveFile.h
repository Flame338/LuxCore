#pragma once

#include "FairSharedMutex.h"
#include "Indexer.h"
#include "LuxCore.h"
#include "MemoryStats.h"
#include "Utf8.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace luxcore::detail {

inline std::uint64_t next_save_number() {
    static std::atomic<std::uint64_t> counter = 0;
    return counter.fetch_add(1, std::memory_order_relaxed);
}

class FileSink {
private:
    std::ofstream out;
    const std::string& path;

    void check() {
        if (!out) {
            throw IoError("LuxCore: failed to write " + path);
        }
    }

public:
    FileSink(const std::filesystem::path& file, const std::string& path)
        : out(file, std::ios::binary | std::ios::trunc), path(path) {
        if (!out) {
            throw IoError("LuxCore: cannot open " + path + " for writing");
        }
    }

    void write(std::string_view bytes) {
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        check();
    }

    void close() {
        out.close();
        check();
    }

    void close_quietly() {
        out.close();
    }
};

template <typename Sink = FileSink, typename... SinkArguments>
void save_snapshot(FairSharedMutex& mutex, const Indexer& indexer, const std::string& path,
                   SinkArguments&&... sink_arguments) {
    const std::filesystem::path file = utf8::path(path);
    std::filesystem::path temporary = file;
    temporary += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(next_save_number()) + ".tmp";
    std::error_code ignored;
    std::string bytes;
    {
        std::shared_lock lock(mutex);
        auto timed = index_clocks().serialize.time();
        bytes = indexer.serialize();
    }
    {
        Sink sink(temporary, path, std::forward<SinkArguments>(sink_arguments)...);
        try {
            auto timed = index_clocks().write.time();
            sink.write(bytes);
            sink.close();
        } catch (...) {
            sink.close_quietly();
            std::filesystem::remove(temporary, ignored);
            throw;
        }
    }
    std::error_code renamed;
    std::filesystem::rename(temporary, file, renamed);
    if (renamed) {
        std::filesystem::remove(temporary, ignored);
        throw IoError("LuxCore: cannot replace " + path + ": " + renamed.message());
    }
}

}
