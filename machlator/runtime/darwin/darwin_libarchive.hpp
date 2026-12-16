#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// The part of libarchive's write API that macOS games use (Control's libmetalirconverter.dylib:
// llvm::air::MetalLibObjectWriter::writeSources and metallib::CreateDepArchiveForModule build a tar.bz2 in memory):
// archive_write_new / set_format_pax_restricted / add_filter_bzip2 / open_memory or open with callbacks /
// write_header / write_data / close / free, and archive_entry_new / set_pathname / set_size / set_filetype / set_perm /
// clear / free. The tar is POSIX ustar with pax extended headers where a field does not fit (libarchive's
// "pax_restricted"), the bzip2 stream is written by this file's own encoder (BWT, MTF, Huffman: the format of
// bzip2 1.0). No dependency on the rest of the runtime: the functions are registered by darwin_libsystem_ext.cpp and
// tested on the PC (tests/test_darwin/run_libarchive_test.py).

namespace machlator::darwin {

// bzip2 stream of `data` (block size 900k, "BZh9").
std::vector<uint8_t> bzip2_compress(const uint8_t* data, size_t size);

}  // namespace machlator::darwin

extern "C" {
// libarchive's ABI (struct archive* / struct archive_entry* are opaque). Return codes: ARCHIVE_OK 0, ARCHIVE_WARN -20,
// ARCHIVE_FAILED -25, ARCHIVE_FATAL -30.
void* mlr_archive_write_new();
int mlr_archive_write_set_format_pax_restricted(void* a);
int mlr_archive_write_add_filter_bzip2(void* a);
int mlr_archive_write_open_memory(void* a, void* buf, size_t size, size_t* used);
int mlr_archive_write_open(void* a, void* client, int (*open_cb)(void*, void*),
                           long (*write_cb)(void*, void*, const void*, size_t), int (*close_cb)(void*, void*));
int mlr_archive_write_header(void* a, void* entry);
long mlr_archive_write_data(void* a, const void* buf, size_t size);
int mlr_archive_write_close(void* a);
int mlr_archive_write_free(void* a);
const char* mlr_archive_error_string(void* a);
void* mlr_archive_entry_new();
void mlr_archive_entry_free(void* e);
void* mlr_archive_entry_clear(void* e);
void mlr_archive_entry_set_pathname(void* e, const char* path);
void mlr_archive_entry_set_size(void* e, int64_t size);
void mlr_archive_entry_set_filetype(void* e, unsigned type);
void mlr_archive_entry_set_perm(void* e, unsigned perm);
}
