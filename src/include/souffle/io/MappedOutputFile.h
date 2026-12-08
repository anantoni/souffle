/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file MappedOutputFile.h
 *
 * An output file that several threads fill at once, each at a known offset.
 *
 * A file written with write() takes one copy into the page cache at a time,
 * because the file system locks the file for each write (on ext4 about
 * 6.5 GB/s for one file, however many threads write). Here the file is
 * preallocated (fallocate) and mapped in segments, and threads copy their
 * bytes into the mapping in parallel. A segment is unmapped as soon as all
 * its bytes are copied; close() trims the file to its exact size.
 *
 * Threads: prepare() runs on one thread, with increasing ends. copy() may run
 * on any thread for a range below an end that prepare() has returned for,
 * provided that prepare() call happens before the copy (for example through
 * a task queue). close() runs after all copies.
 *
 ***********************************************************************/

#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

namespace souffle {

class MappedOutputFile {
public:
    MappedOutputFile() = default;
    MappedOutputFile(const MappedOutputFile&) = delete;
    MappedOutputFile& operator=(const MappedOutputFile&) = delete;

    ~MappedOutputFile() {
        unmapAll();
        if (fd >= 0) {
            ::close(fd);
        }
    }

    /**
     * Open `path` (an existing file whose first `start` bytes are written) to fill it from
     * offset `start` on. False if this file cannot be preallocated or mapped (for example
     * on a file system without fallocate): then the file is as before (see failedOpenError())
     * and the caller writes the usual way.
     */
    bool open(const std::string& path, std::size_t start) {
#ifdef __linux__
        fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        const std::size_t first = start / SEGMENT;
        mappedEnd = first * SEGMENT;
        // try the first segment now: fall back before any byte is placed
        if (!growSegment()) {
            const int err = errno;
            unmapAll();
            // undo a fallocate that extended the file
            if (::ftruncate(fd, static_cast<off_t>(start)) != 0) {
                openError = errno;
            }
            ::close(fd);
            fd = -1;
            errno = err;
            return false;
        }
        // bytes before `start` (a header) count as filled
        segment(first).filled.store(start - first * SEGMENT);
        return true;
#else
        (void)path;
        (void)start;
        return false;
#endif
    }

    /** After open() returned false: an errno if it could not undo its changes to the file (0 if none). */
    int failedOpenError() const {
        return openError;
    }

    /** Make the bytes below file offset `end` writable. 0 on success, otherwise an errno. */
    int prepare(std::size_t end) {
        if (openError != 0) {
            return openError;
        }
        while (mappedEnd < end) {
            if (!growSegment()) {
                return errno != 0 ? errno : EIO;
            }
        }
        return 0;
    }

    /** Copy `len` bytes to file offset `offset` (below a prepared end). Thread-safe. */
    void copy(std::size_t offset, const char* data, std::size_t len) {
        while (len > 0) {
            const std::size_t k = offset / SEGMENT;
            const std::size_t in = offset - k * SEGMENT;
            const std::size_t n = std::min(len, SEGMENT - in);
            Segment& seg = segment(k);
            std::memcpy(seg.addr + in, data, n);
            if (seg.filled.fetch_add(n) + n == SEGMENT) {
                // last bytes of the segment: nobody uses its mapping any more
                ::munmap(seg.addr, SEGMENT);
                seg.addr = nullptr;
            }
            offset += n;
            data += n;
            len -= n;
        }
    }

    /** Unmap, trim the file to `size` bytes and close it. 0 on success, otherwise an errno. */
    int close(std::size_t size) {
        unmapAll();
        int err = 0;
        if (fd >= 0) {
            if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
                err = errno;
            }
            if (::close(fd) != 0 && err == 0) {
                err = errno;
            }
            fd = -1;
        }
        return err;
    }

private:
    static constexpr std::size_t SEGMENT = std::size_t(256) << 20;
    static constexpr std::size_t CHUNK = 1024;   // segments per table chunk
    static constexpr std::size_t CHUNKS = 1024;  // at most 256 TiB

    struct Segment {
        char* addr = nullptr;
        std::atomic<std::size_t> filled{0};
    };

    Segment& segment(std::size_t k) {
        return table[k / CHUNK][k % CHUNK];
    }

    /** Preallocate and map the next segment. False (errno set) on failure. */
    bool growSegment() {
        const std::size_t k = mappedEnd / SEGMENT;
        if (k / CHUNK >= CHUNKS) {
            errno = EFBIG;
            return false;
        }
        if (!table[k / CHUNK]) {
            table[k / CHUNK] = std::make_unique<Segment[]>(CHUNK);
        }
#ifdef __linux__
        // allocate blocks and extend the file: stores into the mapping then never fail for space
        if (::fallocate(fd, 0, static_cast<off_t>(mappedEnd), static_cast<off_t>(SEGMENT)) != 0) {
            return false;
        }
        void* p = ::mmap(nullptr, SEGMENT, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(mappedEnd));
        if (p == MAP_FAILED) {
            return false;
        }
        segment(k).addr = static_cast<char*>(p);
#endif
        mappedEnd += SEGMENT;
        return true;
    }

    void unmapAll() {
        for (std::size_t c = 0; c < CHUNKS; ++c) {
            if (!table[c]) {
                continue;
            }
            for (std::size_t i = 0; i < CHUNK; ++i) {
                Segment& seg = table[c][i];
                if (seg.addr != nullptr) {
                    ::munmap(seg.addr, SEGMENT);
                    seg.addr = nullptr;
                }
            }
        }
    }

    int fd = -1;
    int openError = 0;
    std::size_t mappedEnd = 0;  // file offset up to which segments are allocated and mapped
    std::unique_ptr<Segment[]> table[CHUNKS];
};

}  // namespace souffle
