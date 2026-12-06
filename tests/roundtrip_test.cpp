#include "axiom/archive.hpp"
#include "axiom/axiom.hpp"
#include "archive/container_internal.hpp"
#include "archive/file_search.hpp"
#include "archive/decoded_block_budget.hpp"
#include "archive/sfx_image.hpp"
#include "sfx/sfx_config.hpp"
#include "sfx/sfx_options.hpp"
#include "codec/block.hpp"
#include "codec/external_codecs.hpp"
#include "codec/fast_lz.hpp"
#include "codec/lz77.hpp"
#include "codec/lz77_split.hpp"
#include "codec/transform.hpp"
#include "core/checksum.hpp"
#include "core/crypto.hpp"
#include "core/exclusive_file.hpp"
#include "core/benchmark_corpus.hpp"
#include "core/benchmark_statistics.hpp"
#include "core/archive.hpp"
#include "core/cpu.hpp"
#include "core/hash.hpp"
#include "core/file_replace.hpp"
#include "core/file_meta.hpp"
#include "core/input_filter.hpp"
#include "core/reed_solomon.hpp"
#include "core/task_executor.hpp"
#include "entropy/huffman.hpp"
#include "entropy/range.hpp"
#include "gui/archive_feature_options.hpp"
#include "gui/archive_update_plan.hpp"
#include "gui/extract_batch.hpp"
#include "gui/file_manager_model.hpp"
// miniz declares its full static helper set in the header, so every
// translation unit that includes it leaves most of them unused. The
// vendored file is dependency-locked and cannot carry the suppression.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "third_party/miniz/miniz.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "check.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
// rpcndr.h, pulled in by aclapi.h, defines `small` as a macro.
#ifdef small
#undef small
#endif
#endif

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if !defined(_WIN32) && (defined(__linux__) || defined(__APPLE__))
#include <sys/xattr.h>
#endif

#include <algorithm>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::uint32_t test_read_le32(const std::vector<std::uint8_t>& bytes,
                             std::size_t offset);

template <typename Fn>
void expect_throws(
    Fn&& fn,
    const std::source_location& where = std::source_location::current());

#if defined(_WIN32)
std::optional<std::filesystem::path> bundled_7z_for_tests();
#endif

std::vector<std::uint8_t> bytes_from_string(const std::string& text) {
    return {text.begin(), text.end()};
}

#if defined(_WIN32)
std::string utf8_bytes(std::u8string_view text) {
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
#endif

void expect_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto archive = axiom::compress(input);
    const auto restored = axiom::decompress(archive);
    AXIOM_CHECK(restored == input);
}

void expect_huffman_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto encoded = axiom::entropy::encode_huffman(input);
    AXIOM_CHECK(encoded.has_value());

    const auto restored = axiom::entropy::decode_huffman(*encoded, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_order1_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto encoded = axiom::entropy::encode_order1(input);
    AXIOM_CHECK(encoded.has_value());

    const auto restored = axiom::entropy::decode_order1(*encoded, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_rans_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto encoded = axiom::entropy::encode_rans(input);
    AXIOM_CHECK(encoded.has_value());

    const auto restored = axiom::entropy::decode_rans(*encoded, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_rans_order1_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto encoded = axiom::entropy::encode_rans_order1(input);
    AXIOM_CHECK(encoded.has_value());

    const auto restored = axiom::entropy::decode_rans_order1(*encoded, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_parallel_block_roundtrip(const std::vector<std::uint8_t>& input) {
    axiom::CompressionOptions options;
    options.block_size = 1024;
    options.thread_count = 4;

    const auto encoded = axiom::codec::encode_parallel_blocks(input, options);
    const auto restored = axiom::codec::decode_parallel_blocks(encoded, input.size(), options.thread_count);
    AXIOM_CHECK(restored == input);

    const auto frames = axiom::codec::inspect_parallel_block_frames(
        encoded, input.size());
    AXIOM_CHECK(!frames.empty());
    std::size_t covered = 0;
    for (const auto& frame : frames) {
        AXIOM_CHECK(frame.uncompressed_offset == covered);
        AXIOM_CHECK(frame.frame_offset <= encoded.size());
        AXIOM_CHECK(frame.frame_size <= encoded.size() - frame.frame_offset);
        std::vector<std::uint8_t> frame_output(frame.uncompressed_size);
        const auto frame_bytes = std::span<const std::uint8_t>(
            encoded.data() + frame.frame_offset, frame.frame_size);
        axiom::codec::decode_parallel_block_frame(
            frame_bytes, frame_output, frame.codec);
        AXIOM_CHECK(std::equal(
            frame_output.begin(), frame_output.end(),
            input.begin() + static_cast<std::ptrdiff_t>(frame.uncompressed_offset)));
        covered += frame.uncompressed_size;
    }
    AXIOM_CHECK(covered == input.size());
    auto truncated = encoded;
    truncated.pop_back();
    bool rejected_truncation = false;
    try {
        (void)axiom::codec::inspect_parallel_block_frames(
            truncated, input.size());
    } catch (const std::exception&) {
        rejected_truncation = true;
    }
    AXIOM_CHECK(rejected_truncation);
}

void expect_fast_lz_roundtrip(const std::vector<std::uint8_t>& input) {
    axiom::CompressionOptions options;
    options.use_fast_lz = true;
    options.nice_length = 64;

    const auto encoded = axiom::codec::encode_fast_lz(input, options);
    AXIOM_CHECK(axiom::codec::decode_fast_lz(encoded, input.size()) == input);

    const auto lz77 = axiom::codec::encode_fast_lz77(input, options);
    AXIOM_CHECK(axiom::codec::decode_lz77(lz77, input.size()) == input);

    const auto archive = axiom::compress(input, options);
    AXIOM_CHECK(axiom::decompress(archive) == input);
}

void expect_split_stream_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto lz77 = axiom::codec::encode_lz77(input, {});
    const auto split = axiom::codec::encode_lz77_split_streams(lz77);
    const auto restored = axiom::codec::decode_lz77_split_streams(split, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_slot_split_stream_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto lz77 = axiom::codec::encode_lz77(input, {});
    const auto slots = axiom::codec::encode_lz77_split_streams_slots(lz77);
    AXIOM_CHECK(slots.has_value());

    const auto restored = axiom::codec::decode_lz77_split_streams_slots(*slots, input.size());
    AXIOM_CHECK(restored == input);

    const auto payloads = axiom::codec::encode_lz77_split_payloads(lz77);
    if (payloads.contextual_slots) {
        std::vector<std::uint8_t> contextual_restored(input.size());
        axiom::codec::decode_lz77_contextual_slot_streams_into(
            *payloads.contextual_slots, contextual_restored);
        AXIOM_CHECK(contextual_restored == input);

        const auto context_split = axiom::codec::encode_lz77_context_split_streams(
            input, lz77, *payloads.slots, *payloads.contextual_slots);
        AXIOM_CHECK(context_split.contextual_slots.has_value());
        std::fill(contextual_restored.begin(), contextual_restored.end(),
                  std::uint8_t{0});
        axiom::codec::decode_lz77_contextual_slot_context_split_streams_into(
            *context_split.contextual_slots, contextual_restored);
        AXIOM_CHECK(contextual_restored == input);
    }
}

std::size_t skip_test_varuint(std::span<const std::uint8_t> encoded,
                              std::size_t& cursor) {
    std::size_t value = 0;
    unsigned shift = 0;
    while (cursor < encoded.size() && shift < sizeof(std::size_t) * 8) {
        const auto byte = encoded[cursor++];
        value |= static_cast<std::size_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
        shift += 7;
    }
    AXIOM_CHECK(false);
    return 0;
}

std::size_t split_literal_mode_offset(std::span<const std::uint8_t> encoded) {
    std::size_t cursor = 0;
    for (unsigned stream = 0; stream < 5; ++stream) {
        (void)skip_test_varuint(encoded, cursor);
        AXIOM_CHECK(cursor < encoded.size());
        ++cursor;  // Stream codec.
        const auto payload_size = skip_test_varuint(encoded, cursor);
        AXIOM_CHECK(payload_size <= encoded.size() - cursor);
        cursor += payload_size;
    }
    AXIOM_CHECK(cursor < encoded.size());
    return cursor;
}

void test_full_previous_literal_mode() {
    // A seeded first-order source has near-uniform bytes globally but only four
    // likely successors per previous byte. It exercises the encoder-selected
    // context map without relying on a benchmark corpus fixture.
    std::mt19937 rng(0xF011CAFEu);
    std::vector<std::uint8_t> input(1u << 20);
    std::uint8_t previous = 0x5Au;
    for (auto& byte : input) {
        const auto choice = static_cast<std::uint8_t>(rng() & 3u);
        byte = static_cast<std::uint8_t>(previous * 13u + choice * 61u + 17u);
        previous = byte;
    }

    const auto lz77 = axiom::codec::encode_lz77(input, {});
    const auto legacy = axiom::codec::encode_lz77_split_payloads(lz77);
    AXIOM_CHECK(legacy.slots.has_value());
    AXIOM_CHECK(legacy.contextual_slots.has_value());
    const auto encoded = axiom::codec::encode_lz77_context_split_streams(
        input, lz77, *legacy.slots, *legacy.contextual_slots);
    AXIOM_CHECK(encoded.slots.has_value());

    const auto mode_offset = split_literal_mode_offset(*encoded.slots);
    AXIOM_CHECK((*encoded.slots)[mode_offset] == 3u);
    std::vector<std::uint8_t> restored(input.size());
    axiom::codec::decode_lz77_context_split_streams_into(*encoded.slots, restored);
    AXIOM_CHECK(restored == input);

    auto expect_decode_rejected = [&](const std::vector<std::uint8_t>& payload) {
        bool threw = false;
        try {
            axiom::codec::decode_lz77_context_split_streams_into(payload, restored);
        } catch (const std::exception&) {
            threw = true;
        }
        AXIOM_CHECK(threw);
    };

    auto invalid_cluster_count = *encoded.slots;
    AXIOM_CHECK(mode_offset + 1 < invalid_cluster_count.size());
    invalid_cluster_count[mode_offset + 1] = 0;
    expect_decode_rejected(invalid_cluster_count);

    auto invalid_context_map = *encoded.slots;
    const auto cluster_count = invalid_context_map[mode_offset + 1];
    AXIOM_CHECK(cluster_count > 0);
    AXIOM_CHECK(mode_offset + 2 < invalid_context_map.size());
    invalid_context_map[mode_offset + 2] = cluster_count;
    expect_decode_rejected(invalid_context_map);
}

void expect_nested_task_executor() {
    axiom::core::TaskExecutor executor(8);
    std::atomic_size_t completed = 0;
    auto parent = executor.submit([&] {
        std::vector<std::future<std::size_t>> children;
        children.reserve(256);
        for (std::size_t i = 0; i < 256; ++i) {
            children.push_back(executor.submit([&, i] {
                completed.fetch_add(1, std::memory_order_relaxed);
                return i;
            }));
        }
        std::size_t sum = 0;
        for (auto& child : children) {
            sum += executor.wait(child);
        }
        return sum;
    });

    AXIOM_CHECK(executor.wait(parent) == (255u * 256u) / 2u);
    AXIOM_CHECK(completed.load(std::memory_order_relaxed) == 256);
}

void expect_sequence_stream_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto lz77 = axiom::codec::encode_lz77(input, {});
    const auto sequences =
        axiom::codec::encode_lz77_sequence_streams(input, lz77, /*fast=*/false);
    AXIOM_CHECK(sequences.has_value());
    AXIOM_CHECK(axiom::codec::decode_lz77_sequence_streams(*sequences, input.size()) == input);
    AXIOM_CHECK(!axiom::codec::encode_lz77_sequence_streams(
        input, lz77, /*fast=*/false, /*maximum_useful_size=*/0));

    const auto candidates =
        axiom::codec::encode_lz77_payload_candidates(input, lz77, /*fast=*/false);
    AXIOM_CHECK(candidates.sequence || candidates.split || candidates.slots);
    if (candidates.sequence) {
        AXIOM_CHECK(*candidates.sequence == *sequences);
        AXIOM_CHECK(axiom::codec::decode_lz77_sequence_streams(
                        *candidates.sequence, input.size()) == input);
    }
    if (candidates.split) {
        AXIOM_CHECK(axiom::codec::decode_lz77_split_streams(
                        *candidates.split, input.size()) == input);
    }
    if (candidates.slots) {
        AXIOM_CHECK(axiom::codec::decode_lz77_split_streams_slots(
                        *candidates.slots, input.size()) == input);
    }
}

// The fast entropy chooser must produce archives that decode identically; only
// the encoder's coder selection differs from the full bake-off.
void expect_fast_entropy_roundtrip(const std::vector<std::uint8_t>& input) {
    const auto lz77 = axiom::codec::encode_lz77(input, {});

    const auto split = axiom::codec::encode_lz77_split_streams(lz77, /*fast=*/true);
    AXIOM_CHECK(axiom::codec::decode_lz77_split_streams(split, input.size()) == input);

    if (auto slots = axiom::codec::encode_lz77_split_streams_slots(lz77, /*fast=*/true)) {
        AXIOM_CHECK(axiom::codec::decode_lz77_split_streams_slots(*slots, input.size()) == input);
    }
}

// End-to-end through compress()/decompress() with the fast speed knobs engaged.
void expect_fast_archive_roundtrip(const std::vector<std::uint8_t>& input) {
    axiom::CompressionOptions options;
    options.fast_entropy = true;
    options.lazy_matching = true;
    options.max_chain_depth = 16;
    const auto archive = axiom::compress(input, options);
    AXIOM_CHECK(axiom::decompress(archive) == input);
}

void test_compression_level_presets() {
    axiom::CompressionOptions fast;
    axiom::apply_compression_level(fast, 0);
    AXIOM_CHECK(fast.use_fast_lz);
    AXIOM_CHECK(fast.fast_entropy);
    AXIOM_CHECK(!fast.lazy_matching);
    AXIOM_CHECK(fast.max_chain_depth == 8);

    axiom::CompressionOptions balanced;
    axiom::apply_compression_level(balanced, 5);
    AXIOM_CHECK(!balanced.use_fast_lz);
    AXIOM_CHECK(!balanced.use_tree_matcher);
    AXIOM_CHECK(!balanced.fast_entropy);
    AXIOM_CHECK(balanced.lazy_matching);
    AXIOM_CHECK(balanced.max_chain_depth == 128);

    axiom::CompressionOptions stronger_chain;
    axiom::apply_compression_level(stronger_chain, 6);
    AXIOM_CHECK(!stronger_chain.use_tree_matcher);
    AXIOM_CHECK(stronger_chain.max_chain_depth == 256);
    AXIOM_CHECK(stronger_chain.nice_length == 192);

    axiom::CompressionOptions lazy_tree;
    lazy_tree.lazy_matching = false;
    axiom::apply_compression_level(lazy_tree, 7);
    AXIOM_CHECK(lazy_tree.use_tree_matcher);
    AXIOM_CHECK(lazy_tree.lazy_matching);
    AXIOM_CHECK(!lazy_tree.enable_optimal_parser);

    axiom::CompressionOptions wide_tree;
    axiom::apply_compression_level(wide_tree, 8);
    AXIOM_CHECK(wide_tree.use_tree_matcher);
    AXIOM_CHECK(!wide_tree.lazy_matching);
    AXIOM_CHECK(wide_tree.max_chain_depth == 128);
    AXIOM_CHECK(wide_tree.block_size == (32u << 20));
    AXIOM_CHECK(wide_tree.window_size == (32u << 20));
    wide_tree.thread_count = 16;
    const auto physical_threads = std::max<std::size_t>(
        1, axiom::core::physical_core_count());
    const auto geometry_threads = std::min<std::size_t>(16, physical_threads);
    const auto expected_auto_block = std::min<std::size_t>(
        wide_tree.block_size,
        std::max<std::size_t>(1u << 20,
                              ((64u << 20) + geometry_threads - 1) / geometry_threads));
    AXIOM_CHECK(axiom::codec::effective_parallel_block_size(64u << 20, wide_tree) ==
                expected_auto_block);

    const auto logical_threads = axiom::core::logical_processor_count();
    if (logical_threads > physical_threads) {
        auto smt_request = wide_tree;
        smt_request.thread_count = logical_threads;
        auto physical_request = wide_tree;
        physical_request.thread_count = physical_threads;
        AXIOM_CHECK(axiom::codec::effective_parallel_block_size(64u << 20, smt_request) ==
                    axiom::codec::effective_parallel_block_size(64u << 20,
                                                                physical_request));
    }

    axiom::CompressionOptions maximum;
    axiom::apply_compression_level(maximum, 99);
    AXIOM_CHECK(maximum.use_tree_matcher);
    AXIOM_CHECK(!maximum.use_fast_lz);
    AXIOM_CHECK(maximum.max_chain_depth == 384);
    AXIOM_CHECK(maximum.max_match == 4096);
    AXIOM_CHECK(maximum.block_size == (64u << 20));
    AXIOM_CHECK(maximum.window_size == (64u << 20));
    AXIOM_CHECK(!maximum.optimal_two_pass);
    AXIOM_CHECK(maximum.auto_block_size_for_threads);

    const auto automatic_workers = axiom::codec::effective_thread_count(
        0, std::numeric_limits<std::size_t>::max());
    AXIOM_CHECK(axiom::core::logical_processor_count() >= 1);
    AXIOM_CHECK(axiom::core::physical_core_count() <=
                axiom::core::logical_processor_count());
    AXIOM_CHECK(axiom::codec::effective_compression_thread_count(
                    0, std::numeric_limits<std::size_t>::max()) ==
                automatic_workers);
}
void expect_tree_lz77_roundtrip(const std::vector<std::uint8_t>& input) {
    axiom::CompressionOptions options;
    options.use_tree_matcher = true;
    const auto lz77 = axiom::codec::encode_lz77(input, options);
    const auto restored = axiom::codec::decode_lz77(lz77, input.size());
    AXIOM_CHECK(restored == input);
}

// Drive the cyclic-window tree matcher with a window much smaller than the input
// so the cyclic buffer wraps many times and node deletion is exercised. Any
// tree-logic bug surfaces as a decode mismatch (matches are byte-validated, so a
// bad match cannot corrupt the stream — only fail to round-trip if reps drift).
void expect_tree_lz77_windowed_roundtrip(const std::vector<std::uint8_t>& input,
                                         std::size_t window_size) {
    axiom::CompressionOptions options;
    options.use_tree_matcher = true;
    options.window_size = window_size;
    const auto lz77 = axiom::codec::encode_lz77(input, options);
    const auto restored = axiom::codec::decode_lz77(lz77, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_lazy_lz77_roundtrip(const std::vector<std::uint8_t>& input) {
    axiom::CompressionOptions options;
    options.lazy_matching = true;
    options.max_chain_depth = 16;  // shallow chain is where lazy matters most
    const auto lz77 = axiom::codec::encode_lz77(input, options);
    const auto restored = axiom::codec::decode_lz77(lz77, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_optimal_lz77_roundtrip(const std::vector<std::uint8_t>& input) {
    axiom::CompressionOptions options;
    options.optimal_chain_depth = 2;
    options.max_parser_candidates = 2;

    const auto lz77 = axiom::codec::encode_lz77_optimal(input, options);
    const auto restored = axiom::codec::decode_lz77(lz77, input.size());
    AXIOM_CHECK(restored == input);
}

void expect_external_codec_roundtrip(const std::vector<std::uint8_t>& input) {
    constexpr std::array methods{
        axiom::CompressionMethod::zstandard,
        axiom::CompressionMethod::lzma2,
        axiom::CompressionMethod::deflate,
    };
    for (const auto method : methods) {
        axiom::CompressionOptions options;
        options.method = method;
        options.block_size = 256u << 10;
        axiom::apply_compression_level(options, 5);
        const auto archive = axiom::compress(input, options);
        AXIOM_CHECK(archive.size() > 12);
        AXIOM_CHECK(archive[8] == 10 && archive[9] == 0);
        AXIOM_CHECK(archive[10] >= 8 && archive[10] <= 10);
        AXIOM_CHECK(axiom::decompress(archive) == input);
        if (method == axiom::CompressionMethod::lzma2) {
            auto oversized_dictionary = archive;
            const auto header =
                axiom::core::read_archive_header(oversized_dictionary);
            oversized_dictionary[header.payload_offset + 16] = 40;
            bool bounded = false;
            try {
                (void)axiom::decompress(oversized_dictionary);
            } catch (const std::exception&) {
                bounded = true;
            }
            AXIOM_CHECK(bounded);
        }

        auto truncated = archive;
        truncated.pop_back();
        bool rejected = false;
        try {
            (void)axiom::decompress(truncated);
        } catch (const std::exception&) {
            rejected = true;
        }
        AXIOM_CHECK(rejected);
    }
}

void expect_lzma_multichunk_settings_roundtrip() {
    std::vector<std::uint8_t> input(300u << 10);
    for (std::size_t index = 0; index < input.size(); ++index) {
        input[index] = static_cast<std::uint8_t>(
            "Axiom-LZMA2-parameter-boundary"[index % 30]);
    }
    axiom::CompressionOptions options;
    options.method = axiom::CompressionMethod::lzma2;
    options.codec_level = 9;
    options.block_size = 256u << 10;
    options.lzma_dictionary_size = 256u << 10;
    options.lzma_fast_bytes = 273;
    options.lzma_binary_tree = true;
    const auto archive = axiom::compress(input, options);
    AXIOM_CHECK(axiom::decompress(archive) == input);
}

void test_four_gib_dictionary_boundaries() {
    std::vector<std::uint8_t> input(2u << 20);
    for (std::size_t index = 0; index < input.size(); ++index) {
        input[index] = static_cast<std::uint8_t>(
            ((index / 4096) * 29 + (index % 251)) & 0xFFu);
    }

    // The native Axiom path accepts the conventional 4 GiB setting, but the
    // emitted distances remain capped at the largest u32 value.
    axiom::CompressionOptions axiom_options;
    axiom::apply_compression_level(axiom_options, 5);
    axiom_options.method = axiom::CompressionMethod::axiom;
    axiom_options.use_tree_matcher = true;
    axiom_options.enable_optimal_parser = false;
    axiom_options.thread_count = 1;
    axiom_options.auto_block_size_for_threads = false;
    axiom_options.enable_file_filters = false;
    axiom_options.block_size = std::size_t{4} << 30;
    axiom_options.window_size = std::size_t{4} << 30;
    const auto axiom_archive = axiom::compress(input, axiom_options);
    AXIOM_CHECK(axiom::decompress(axiom_archive) == input);

    auto invalid_axiom = axiom_options;
    invalid_axiom.window_size = (std::size_t{4} << 30) + 1;
    expect_throws([&] {
        (void)axiom::codec::encode_lz77(input, invalid_axiom);
    });

    // An explicit 4 GiB LZMA2 dictionary raises the AXEC chunk geometry to the
    // same u32 ceiling. The short test input keeps the effective SDK allocation
    // small while still exercising the large on-stream chunk_size field.
    axiom::CompressionOptions lzma_options;
    lzma_options.method = axiom::CompressionMethod::lzma2;
    lzma_options.codec_level = 1;
    lzma_options.lzma_dictionary_size = axiom::kMaxLzmaDictionarySize;
    lzma_options.block_size = axiom::kMaxLzmaDictionarySize;
    lzma_options.thread_count = 1;
    lzma_options.auto_block_size_for_threads = false;
    lzma_options.enable_file_filters = false;
    const auto lzma_archive = axiom::compress(input, lzma_options);
    const auto lzma_header = axiom::core::read_archive_header(lzma_archive);
    AXIOM_CHECK(lzma_header.codec == axiom::core::CodecId::lzma2);
    AXIOM_CHECK(test_read_le32(lzma_archive, lzma_header.payload_offset + 8) ==
                std::numeric_limits<std::uint32_t>::max());
    AXIOM_CHECK(axiom::decompress(lzma_archive) == input);

    auto invalid_lzma = lzma_options;
    invalid_lzma.lzma_dictionary_size = (std::size_t{4} << 30) + 1;
    expect_throws([&] {
        (void)axiom::codec::encode_external_codec(
            input, axiom::CompressionMethod::lzma2, invalid_lzma);
    });

    // Property 40 is the LZMA2 encoding of UINT32_MAX. A zero-chunk payload
    // avoids allocating a dictionary while proving both full and frame-index
    // readers accept the new maximum geometry.
    const std::vector<std::uint8_t> maximum_property_payload{
        'A', 'X', 'E', 'C', 1, 1, 0, 0,
        0xFF, 0xFF, 0xFF, 0xFF,
        0, 0, 0, 0,
        40};
    const auto frames = axiom::codec::inspect_external_codec_frames(
        maximum_property_payload, axiom::CompressionMethod::lzma2, 0);
    AXIOM_CHECK(frames.empty());
    AXIOM_CHECK(axiom::codec::decode_external_codec(
                    maximum_property_payload, axiom::CompressionMethod::lzma2, 0, {})
                .empty());
}

void test_swarm_extended_levels() {
    // More than two fixed swarm segments, with recurring pages that exercise
    // both local matches and lookups into completed earlier segments.
    std::vector<std::uint8_t> page(64u << 10);
    std::uint32_t state = 0xA710CAFEu;
    for (std::size_t i = 0; i < page.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        page[i] = static_cast<std::uint8_t>((state >> 24) ^ (i & 31u));
    }
    std::vector<std::uint8_t> input;
    input.reserve(5u << 20);
    while (input.size() < (5u << 20)) {
        const auto count = std::min(page.size(), (5u << 20) - input.size());
        input.insert(input.end(), page.begin(),
                     page.begin() + static_cast<std::ptrdiff_t>(count));
        input.back() ^= static_cast<std::uint8_t>(input.size() >> 16);
    }

    for (const int level : {1, 8, 9}) {
        axiom::CompressionOptions one_thread;
        axiom::apply_compression_level(one_thread, level);
        one_thread.swarm_parse = true;
        one_thread.thread_count = 1;
        one_thread.window_size = input.size();

        auto four_threads = one_thread;
        four_threads.thread_count = 4;
        const auto serial_schedule = axiom::codec::encode_lz77(input, one_thread);
        const auto parallel_schedule = axiom::codec::encode_lz77(input, four_threads);
        AXIOM_CHECK(parallel_schedule == serial_schedule);
        AXIOM_CHECK(axiom::codec::decode_lz77(parallel_schedule, input.size()) == input);
    }

    // The high-level candidate pipeline must be exactly equivalent to the
    // serial global tree, not merely round-trip compatible. Supplying the same
    // greedy cost model isolates discovery/DP scheduling from model selection.
    const std::vector<std::uint8_t> pipeline_input(
        input.begin(), input.begin() + static_cast<std::ptrdiff_t>(768u << 10));
    for (const int level : {9}) {
        axiom::CompressionOptions serial;
        axiom::apply_compression_level(serial, level);
        serial.window_size = pipeline_input.size();
        serial.thread_count = 4;
        const auto greedy = axiom::codec::encode_lz77(pipeline_input, serial);
        const auto expected =
            axiom::codec::encode_lz77_optimal(pipeline_input, serial, &greedy);

        axiom::core::TaskExecutor executor(4);
        const auto pipelined =
            axiom::codec::encode_lz77_optimal(pipeline_input, serial, &greedy);
        AXIOM_CHECK(pipelined == expected);
        AXIOM_CHECK(axiom::codec::decode_lz77(pipelined, pipeline_input.size()) ==
                    pipeline_input);
    }

    // AXC v9 checkpoint tiles run independent DPs but retain global entropy
    // coding and full-window matches. Their static rep seeds must produce the
    // same bytes regardless of worker scheduling, and malformed framing is
    // rejected before any stream decoding begins.
    axiom::CompressionOptions checkpoint_options;
    axiom::apply_compression_level(checkpoint_options, 9);
    checkpoint_options.swarm_parse = true;
    checkpoint_options.thread_count = 4;
    checkpoint_options.window_size = input.size();
    checkpoint_options.optimal_parse_limit = input.size();
    const auto checkpoint_greedy =
        axiom::codec::encode_lz77(input, checkpoint_options);
    std::optional<std::vector<std::uint8_t>> first_checkpoint_tokens;
    std::optional<std::vector<std::uint8_t>> first_checkpoint_payload;
    {
        axiom::core::TaskExecutor executor(4);
        first_checkpoint_tokens = axiom::codec::encode_lz77_optimal_checkpointed(
            input, checkpoint_options, checkpoint_greedy);
        AXIOM_CHECK(first_checkpoint_tokens.has_value());
        first_checkpoint_payload =
            axiom::codec::encode_lz77_checkpoint_context_streams(
                input, *first_checkpoint_tokens, &executor);
    }
    AXIOM_CHECK(first_checkpoint_payload.has_value());
    std::vector<std::uint8_t> checkpoint_restored(input.size());
    axiom::codec::decode_lz77_checkpoint_context_streams_into(
        *first_checkpoint_payload, checkpoint_restored);
    AXIOM_CHECK(checkpoint_restored == input);
    {
        axiom::core::TaskExecutor executor(3);
        const auto second_tokens = axiom::codec::encode_lz77_optimal_checkpointed(
            input, checkpoint_options, checkpoint_greedy);
        AXIOM_CHECK(second_tokens == first_checkpoint_tokens);
    }
    auto bad_checkpoint_mode = *first_checkpoint_payload;
    bad_checkpoint_mode[0] = 2;
    bool rejected_bad_checkpoint = false;
    try {
        axiom::codec::decode_lz77_checkpoint_context_streams_into(
            bad_checkpoint_mode, checkpoint_restored);
    } catch (const axiom::FormatError&) {
        rejected_bad_checkpoint = true;
    }
    AXIOM_CHECK(rejected_bad_checkpoint);

    // Level 1 normally exits through the byte-token block path. Explicit swarm
    // must instead reach the cooperative LZ77 path and still round-trip through
    // the complete container/candidate bake-off.
    axiom::CompressionOptions fast_swarm;
    axiom::apply_compression_level(fast_swarm, 1);
    fast_swarm.swarm_parse = true;
    fast_swarm.thread_count = 4;
    fast_swarm.block_size = input.size();
    fast_swarm.window_size = input.size();
    fast_swarm.auto_block_size_for_threads = false;
    fast_swarm.enable_file_filters = false;
    const auto archive = axiom::compress(input, fast_swarm);
    AXIOM_CHECK(axiom::decompress(archive) == input);
}

// Reference one-byte-per-step reflected CRC-32, independent of the production
// slice-by-8 tables, so a table-generation bug is caught.
std::uint32_t crc32_reference(const std::vector<std::uint8_t>& data) {
    std::uint32_t state = 0xFFFFFFFFu;
    for (const auto byte : data) {
        state ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            state = (state & 1u) ? (0xEDB88320u ^ (state >> 1)) : (state >> 1);
        }
    }
    return state ^ 0xFFFFFFFFu;
}

// The interleaved rANS must round-trip at every length near the lane boundary,
// for a single-symbol stream (degenerate frequency table), and for skewed data.
// Reed-Solomon erasure coding: any up to `parity` erased shards reconstruct exactly,
// and erasing more than that is reported unrecoverable.
void test_reed_solomon() {
    std::mt19937 rng(0x9E3779B9u);
    for (int trial = 0; trial < 150; ++trial) {
        const int d = 1 + static_cast<int>(rng() % 16);
        const int p = 1 + static_cast<int>(rng() % 6);
        const std::size_t len = 1 + (rng() % 128);
        axiom::core::ReedSolomon rs(d, p);
        const int total = d + p;

        std::vector<std::vector<std::uint8_t>> shards(total, std::vector<std::uint8_t>(len));
        for (int i = 0; i < d; ++i) {
            for (auto& b : shards[static_cast<std::size_t>(i)]) {
                b = static_cast<std::uint8_t>(rng() & 0xFF);
            }
        }
        std::vector<std::span<const std::uint8_t>> dv;
        for (int i = 0; i < d; ++i) {
            dv.emplace_back(shards[static_cast<std::size_t>(i)]);
        }
        std::vector<std::span<std::uint8_t>> pv;
        for (int i = 0; i < p; ++i) {
            pv.emplace_back(shards[static_cast<std::size_t>(d + i)]);
        }
        rs.encode(dv, pv);
        const auto original = shards;

        std::vector<int> idx(static_cast<std::size_t>(total));
        for (int i = 0; i < total; ++i) {
            idx[static_cast<std::size_t>(i)] = i;
        }
        std::shuffle(idx.begin(), idx.end(), rng);
        const int erasures = static_cast<int>(rng() % static_cast<unsigned>(p + 1));
        std::vector<bool> present(static_cast<std::size_t>(total), true);
        for (int e = 0; e < erasures; ++e) {
            present[static_cast<std::size_t>(idx[static_cast<std::size_t>(e)])] = false;
            shards[static_cast<std::size_t>(idx[static_cast<std::size_t>(e)])].assign(len, 0);
        }
        AXIOM_CHECK(rs.reconstruct(shards, present));
        AXIOM_CHECK(shards == original);
    }

    // Losing more shards than there is parity (and dropping below `data` survivors)
    // is unrecoverable.
    axiom::core::ReedSolomon rs(6, 2);
    std::vector<std::vector<std::uint8_t>> shards(8, std::vector<std::uint8_t>(10, 1));
    std::vector<bool> present(8, true);
    present[0] = present[1] = present[2] = false;  // 5 survive < 6 data shards
    AXIOM_CHECK(!rs.reconstruct(shards, present));
}

void test_rans_edges() {
    for (std::size_t len = 0; len <= 40; ++len) {
        std::vector<std::uint8_t> single(len, 0xABu);
        if (auto e = axiom::entropy::encode_rans(single)) {
            AXIOM_CHECK(axiom::entropy::decode_rans(*e, len) == single);
        }

        std::mt19937 rng(static_cast<unsigned>(len) * 2654435761u);
        std::vector<std::uint8_t> skewed(len);
        for (auto& byte : skewed) {
            byte = static_cast<std::uint8_t>((rng() % 4 == 0) ? rng() : 65);  // mostly 'A'
        }
        if (auto e = axiom::entropy::encode_rans(skewed)) {
            AXIOM_CHECK(axiom::entropy::decode_rans(*e, len) == skewed);
        }
    }
}

std::string to_hex(std::span<const std::uint8_t> bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (const auto b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 0x0F];
    }
    return out;
}

void test_blake3() {
    // Official BLAKE3 known-answer vectors — confirms the vendored library is
    // really BLAKE3, not just internally self-consistent.
    AXIOM_CHECK(to_hex(axiom::core::Blake3::hash({})) ==
                "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
    const std::vector<std::uint8_t> abc = {'a', 'b', 'c'};
    AXIOM_CHECK(to_hex(axiom::core::Blake3::hash(abc)) ==
                "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85");

    // Incremental hashing must equal one-shot, across the 1 KiB chunk boundary.
    std::vector<std::uint8_t> data(5000);
    std::mt19937 rng(0xB3u);
    for (auto& byte : data) {
        byte = static_cast<std::uint8_t>(rng());
    }
    axiom::core::Blake3 hasher;
    hasher.update(std::span(data).subspan(0, 1500));
    hasher.update(std::span(data).subspan(1500));
    AXIOM_CHECK(hasher.finalize() == axiom::core::Blake3::hash(data));
}

void test_crc32() {
    // Standard check value: CRC-32/ISO-HDLC of "123456789" is 0xCBF43926.
    const std::vector<std::uint8_t> check = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    AXIOM_CHECK(axiom::core::crc32(check) == 0xCBF43926u);

    // The slice-by-8 kernel must match the reference at every length boundary
    // (the 8-byte stride, its tail, and the empty input).
    std::mt19937 rng(0xC0FFEEu);
    std::vector<std::uint8_t> data;
    for (std::size_t len = 0; len <= 600; ++len) {
        data.resize(len);
        for (auto& byte : data) {
            byte = static_cast<std::uint8_t>(rng());
        }
        AXIOM_CHECK(axiom::core::crc32(data) == crc32_reference(data));
    }

    // Incremental updates must equal a single pass over the concatenation.
    data.resize(500);
    for (auto& byte : data) {
        byte = static_cast<std::uint8_t>(rng());
    }
    auto state = axiom::core::crc32_init();
    state = axiom::core::crc32_update(state, std::span(data).subspan(0, 123));
    state = axiom::core::crc32_update(state, std::span(data).subspan(123));
    AXIOM_CHECK(axiom::core::crc32_final(state) == axiom::core::crc32(data));

    const auto left = std::span(data).subspan(0, 177);
    const auto right = std::span(data).subspan(177);
    const auto combined = axiom::core::crc32_combine(
        axiom::core::crc32(left), axiom::core::crc32(right), right.size());
    AXIOM_CHECK(combined == axiom::core::crc32(data));

    // A large buffer takes the folded (PCLMUL) path where available; walking
    // the same bytes in small prime-sized chunks stays on the scalar path, so
    // this pins the two implementations to each other. The trailing odd sizes
    // exercise every head/tail split around the 16-byte folding granularity.
    data.resize((1u << 20) + 37);
    for (auto& byte : data) {
        byte = static_cast<std::uint8_t>(rng());
    }
    const auto whole = axiom::core::crc32(data);
    AXIOM_CHECK(whole == crc32_reference(data));
    auto chunked = axiom::core::crc32_init();
    for (std::size_t offset = 0; offset < data.size();) {
        const auto step = std::min<std::size_t>(61, data.size() - offset);
        chunked = axiom::core::crc32_update(chunked, std::span(data).subspan(offset, step));
        offset += step;
    }
    AXIOM_CHECK(axiom::core::crc32_final(chunked) == whole);

    // CPU detection must at least run and return a string (content is host-specific).
    AXIOM_CHECK(axiom::core::cpu_features_string() != nullptr);
}

// ---- multi-file archive tests ----------------------------------------------

namespace fs = std::filesystem;

std::vector<std::uint8_t> read_all(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void write_all(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
}

std::vector<std::uint8_t> axar_block_region(const fs::path& path) {
    const auto bytes = read_all(path);
    constexpr std::size_t kFooterSize = 24;
    constexpr std::size_t kHeaderSize = 16;
    AXIOM_CHECK(bytes.size() >= kHeaderSize + kFooterSize);
    std::uint64_t directory_offset = 0;
    for (unsigned index = 0; index < 8; ++index) {
        directory_offset |= static_cast<std::uint64_t>(
            bytes[bytes.size() - kFooterSize + index]) << (index * 8);
    }
    AXIOM_CHECK(directory_offset >= kHeaderSize);
    AXIOM_CHECK(directory_offset <= bytes.size() - kFooterSize);
    return {bytes.begin() + static_cast<std::ptrdiff_t>(kHeaderSize),
            bytes.begin() + static_cast<std::ptrdiff_t>(directory_offset)};
}

std::vector<std::uint8_t> axar_encrypted_block_region(const fs::path& path) {
    const auto bytes = read_all(path);
    constexpr std::size_t kHeaderSize = 16;
    constexpr std::size_t kPreambleLengthSize = 4;
    constexpr std::size_t kFooterSize = 24;
    AXIOM_CHECK(bytes.size() >= kHeaderSize + kPreambleLengthSize + kFooterSize);
    std::uint32_t preamble_size = 0;
    for (unsigned index = 0; index < 4; ++index) {
        preamble_size |= static_cast<std::uint32_t>(bytes[kHeaderSize + index]) << (index * 8);
    }
    const auto block_start = static_cast<std::uint64_t>(kHeaderSize + kPreambleLengthSize) +
        preamble_size;
    std::uint64_t directory_offset = 0;
    for (unsigned index = 0; index < 8; ++index) {
        directory_offset |= static_cast<std::uint64_t>(
            bytes[bytes.size() - kFooterSize + index]) << (index * 8);
    }
    AXIOM_CHECK(block_start <= directory_offset);
    AXIOM_CHECK(directory_offset <= bytes.size() - kFooterSize);
    return {bytes.begin() + static_cast<std::ptrdiff_t>(block_start),
            bytes.begin() + static_cast<std::ptrdiff_t>(directory_offset)};
}

std::vector<std::uint8_t> read_hex_fixture(const std::string& name) {
    const fs::path path = fs::path(__FILE__).parent_path() / "fixtures" / name;
    std::ifstream stream(path);
    if (!stream) {
        throw std::runtime_error("cannot open AXAR fixture: " + path.string());
    }
    std::vector<std::uint8_t> bytes;
    std::string token;
    while (stream >> token) {
        if (token.size() != 2) {
            throw std::runtime_error("invalid AXAR fixture byte: " + token);
        }
        const auto value = std::stoul(token, nullptr, 16);
        if (value > 0xFFu) {
            throw std::runtime_error("AXAR fixture byte is out of range: " + token);
        }
        bytes.push_back(static_cast<std::uint8_t>(value));
    }
    return bytes;
}

// ---- synthetic PE images for the SFX tests ----------------------------------
//
// The SFX layout anchors on the end of the PE image, so these tests need a stub
// whose section table is real enough to locate. This builds the smallest PE32+
// image that satisfies that: one section holding filler bytes.

constexpr std::array<std::uint8_t, 8> kSfxDescriptorMagicBytes = {
    'A', 'X', 'S', 'F', 'X', '2', '\0', '\0'};

void store_le(std::vector<std::uint8_t>& bytes, std::size_t offset,
              std::uint64_t value, std::size_t width) {
    for (std::size_t index = 0; index < width; ++index) {
        bytes[offset + index] = static_cast<std::uint8_t>((value >> (index * 8)) & 0xFF);
    }
}

std::vector<std::uint8_t> synthetic_pe_stub() {
    constexpr std::size_t kPeOffset = 0x40;
    constexpr std::size_t kOptionalHeaderSize = 240;  // PE32+ with 16 directories
    constexpr std::size_t kSectionDataOffset = 512;
    constexpr std::size_t kSectionDataSize = 512;

    std::vector<std::uint8_t> image(kSectionDataOffset + kSectionDataSize, 0);
    image[0] = 'M';
    image[1] = 'Z';
    store_le(image, 0x3C, kPeOffset, 4);
    image[kPeOffset + 0] = 'P';
    image[kPeOffset + 1] = 'E';

    const std::size_t coff = kPeOffset + 4;
    store_le(image, coff + 0, 0x8664, 2);               // Machine: x64
    store_le(image, coff + 2, 1, 2);                    // NumberOfSections
    store_le(image, coff + 16, kOptionalHeaderSize, 2); // SizeOfOptionalHeader
    store_le(image, coff + 18, 0x0022, 2);              // Characteristics

    const std::size_t optional_header = coff + 20;
    store_le(image, optional_header, 0x20B, 2);          // PE32+ magic
    store_le(image, optional_header + 108, 16, 4);       // NumberOfRvaAndSizes
    // Data directories start at +112; the security entry (index 4) stays zero,
    // which is what an unsigned image looks like.

    const std::size_t section = optional_header + kOptionalHeaderSize;
    const std::string name = ".text";
    std::copy(name.begin(), name.end(), image.begin() + static_cast<std::ptrdiff_t>(section));
    store_le(image, section + 8, kSectionDataSize, 4);    // VirtualSize
    store_le(image, section + 12, 0x1000, 4);             // VirtualAddress
    store_le(image, section + 16, kSectionDataSize, 4);   // SizeOfRawData
    store_le(image, section + 20, kSectionDataOffset, 4); // PointerToRawData
    for (std::size_t index = 0; index < kSectionDataSize; ++index) {
        image[kSectionDataOffset + index] = static_cast<std::uint8_t>(index & 0xFF);
    }
    return image;
}

void refresh_sfx_descriptor_crc(std::vector<std::uint8_t>& image,
                                std::size_t descriptor_offset) {
    const auto crc = axiom::core::crc32(std::span<const std::uint8_t>(
        image.data() + descriptor_offset, axiom::kSfxDescriptorSize - 4));
    store_le(image, descriptor_offset + axiom::kSfxDescriptorSize - 4, crc, 4);
}

// Appends a WIN_CERTIFICATE and points the security data directory at it, the
// way signtool does. Used to prove the payload survives signing.
std::vector<std::uint8_t> with_appended_certificate(
    const std::vector<std::uint8_t>& image) {
    std::vector<std::uint8_t> signed_image = image;
    while (signed_image.size() % 8 != 0) signed_image.push_back(0);
    const std::uint64_t certificate_offset = signed_image.size();

    const std::vector<std::uint8_t> blob(128, 0xA5);
    std::vector<std::uint8_t> entry(8, 0);
    store_le(entry, 0, blob.size() + 8, 4);  // dwLength
    store_le(entry, 4, 0x0200, 2);           // wRevision
    store_le(entry, 6, 0x0002, 2);           // wCertificateType
    entry.insert(entry.end(), blob.begin(), blob.end());
    while (entry.size() % 8 != 0) entry.push_back(0);
    signed_image.insert(signed_image.end(), entry.begin(), entry.end());

    std::uint32_t pe_offset = 0;
    for (unsigned index = 0; index < 4; ++index) {
        pe_offset |= static_cast<std::uint32_t>(signed_image[0x3C + index]) << (index * 8);
    }
    const std::size_t optional_header = pe_offset + 4 + 20;
    const std::size_t security = optional_header + 112 + 4 * 8;
    store_le(signed_image, security, certificate_offset, 4);
    store_le(signed_image, security + 4, entry.size(), 4);
    return signed_image;
}

fs::path make_temp_dir() {
    static int counter = 0;
    const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    const auto dir = fs::temp_directory_path() /
                     ("axiom_test_" + std::to_string(stamp) + "_" + std::to_string(counter++));
    fs::create_directories(dir);
    return dir;
}

template <typename Fn>
void expect_throws(
    Fn&& fn,
    const std::source_location& where) {
    bool threw = false;
    try {
        fn();
    } catch (const std::exception&) {
        threw = true;
    }
    if (!threw) {
        std::cerr << "Expected exception at " << where.file_name() << ':'
                  << where.line() << '\n';
    }
    AXIOM_CHECK(threw);
}

void test_benchmark_corpus_generator() {
    axiom::core::BenchmarkCorpusOptions options;
    options.kind = axiom::core::BenchmarkCorpusKind::lz_synthetic;
    options.size = 64u << 10;
    options.window_size = 32u << 10;
    options.segment_size = 16u << 10;
    options.seed = axiom::core::kBenchmarkCorpusDefaultSeed;

    std::size_t reported = 0;
    const auto first = axiom::core::generate_benchmark_corpus(
        options, [&](std::size_t completed) { reported = completed; });
    const auto second = axiom::core::generate_benchmark_corpus(options);
    AXIOM_CHECK(first == second);
    AXIOM_CHECK(reported == options.size);
    const std::array<std::uint8_t, 16> expected_prefix{
        0xb5, 0xa4, 0xbd, 0x80, 0x37, 0x24, 0x7d, 0x9b,
        0x87, 0x44, 0x38, 0x55, 0xc2, 0x45, 0xd6, 0x3f};
    AXIOM_CHECK(std::equal(expected_prefix.begin(), expected_prefix.end(), first.begin()));

    ++options.seed;
    AXIOM_CHECK(axiom::core::generate_benchmark_corpus(options) != first);
    options.kind = axiom::core::BenchmarkCorpusKind::structured_text;
    const auto text = axiom::core::generate_benchmark_corpus(options);
    AXIOM_CHECK(text != first);
    AXIOM_CHECK(std::search(text.begin(), text.end(),
                            std::begin("worker="), std::end("worker=") - 1) != text.end());
    options.kind = axiom::core::BenchmarkCorpusKind::random;
    const auto random = axiom::core::generate_benchmark_corpus(options);
    AXIOM_CHECK(random != first);
    // The default workload must continue to exercise actual match coding,
    // rather than silently degrading into another incompressible byte stream.
    AXIOM_CHECK(axiom::compress(first).size() < axiom::compress(random).size());

    // The production benchmark is above the incompressible-data heuristic's
    // 1 MiB threshold. Synthetic LZ matches are intentionally short and sparse,
    // so verify that the benchmark-specific bypass reaches the real candidate
    // bake-off and still produces a smaller, valid archive.
    options.kind = axiom::core::BenchmarkCorpusKind::lz_synthetic;
    options.size = 4u << 20;
    options.window_size = 1u << 20;
    options.segment_size = options.size;
    const auto large_lz = axiom::core::generate_benchmark_corpus(options);
    axiom::CompressionOptions benchmark_options;
    benchmark_options.bypass_incompressible_heuristic = true;
    const auto large_archive = axiom::compress(large_lz, benchmark_options);
    AXIOM_CHECK(large_archive.size() < large_lz.size());
    AXIOM_CHECK(axiom::decompress(large_archive) == large_lz);
}

void test_rans_contextual_edges() {
    std::mt19937 rng(0xA81C0DEu);
    for (const std::size_t len : {std::size_t{1}, std::size_t{3}, std::size_t{4},
                                  std::size_t{17}, std::size_t{4097},
                                  std::size_t{20000}}) {
        std::vector<std::uint8_t> symbols(len);
        std::vector<std::uint8_t> contexts(len);
        for (std::size_t i = 0; i < len; ++i) {
            contexts[i] = static_cast<std::uint8_t>((i * 13 + rng()) % 64);
            // Give each slot a distinct skew while exercising the full nibble.
            symbols[i] = static_cast<std::uint8_t>(
                ((rng() & 7u) == 0 ? rng() : contexts[i]) & 0x0Fu);
        }
        const auto encoded = axiom::entropy::encode_rans_contextual(
            symbols, contexts, /*context_count=*/64, /*symbol_count=*/16);
        AXIOM_CHECK(encoded.has_value());
        AXIOM_CHECK(axiom::entropy::decode_rans_contextual(
                        *encoded, contexts, /*context_count=*/64,
                        /*symbol_count=*/16) == symbols);
    }
}

void test_sequence_stream_truncation() {
    const auto input = bytes_from_string(
        "sequence stream truncation should never synthesize missing entropy bytes");
    const auto lz77 = axiom::codec::encode_lz77(input, {});
    auto encoded = axiom::codec::encode_lz77_sequence_streams(input, lz77, false);
    AXIOM_CHECK(encoded.has_value() && !encoded->empty());
    encoded->pop_back();
    expect_throws([&] {
        (void)axiom::codec::decode_lz77_sequence_streams(*encoded, input.size());
    });
}

std::size_t find_bytes(const std::vector<std::uint8_t>& haystack, const std::string& needle) {
    const auto* first = reinterpret_cast<const std::uint8_t*>(needle.data());
    auto it = std::search(haystack.begin(), haystack.end(), first, first + needle.size());
    AXIOM_CHECK(it != haystack.end());
    return static_cast<std::size_t>(it - haystack.begin());
}

std::uint16_t test_read_le16(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    AXIOM_CHECK(offset + 2 <= bytes.size());
    return static_cast<std::uint16_t>(bytes[offset] |
                                      (static_cast<std::uint16_t>(bytes[offset + 1]) << 8));
}

std::uint32_t test_read_le32(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    AXIOM_CHECK(offset + 4 <= bytes.size());
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

std::uint64_t test_read_le64(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    AXIOM_CHECK(offset + 8 <= bytes.size());
    std::uint64_t value = 0;
    for (unsigned index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(bytes[offset + index]) << (index * 8);
    }
    return value;
}

void test_write_le16(std::vector<std::uint8_t>& bytes, std::size_t offset,
                     std::uint16_t value) {
    AXIOM_CHECK(offset + 2 <= bytes.size());
    bytes[offset] = static_cast<std::uint8_t>(value);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
}

void test_write_le32(std::vector<std::uint8_t>& bytes, std::size_t offset,
                     std::uint32_t value) {
    AXIOM_CHECK(offset + 4 <= bytes.size());
    bytes[offset] = static_cast<std::uint8_t>(value);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 2] = static_cast<std::uint8_t>(value >> 16);
    bytes[offset + 3] = static_cast<std::uint8_t>(value >> 24);
}

std::vector<std::uint8_t> synthetic_x64_image() {
    std::vector<std::uint8_t> image(768u << 10, 0x90);
    image[0] = 'M';
    image[1] = 'Z';
    test_write_le32(image, 0x3c, 0x80);
    image[0x80] = 'P';
    image[0x81] = 'E';
    image[0x82] = 0;
    image[0x83] = 0;
    test_write_le16(image, 0x84, 0x8664);
    constexpr std::uint32_t target = 0x00402000;
    for (std::size_t pos = 512; pos + 16 <= image.size(); pos += 16) {
        image[pos] = 0xe8;
        test_write_le32(image, pos + 1,
                        target - static_cast<std::uint32_t>(pos + 5));
        image[pos + 5] = 0x48;
        image[pos + 6] = 0x8b;
        image[pos + 7] = 0xc1;
    }
    return image;
}

std::vector<std::uint8_t> synthetic_x64_elf() {
    auto image = synthetic_x64_image();
    image.resize(128u << 10);
    std::fill_n(image.begin(), 0x100, std::uint8_t{0});
    image[0] = 0x7f;
    image[1] = 'E';
    image[2] = 'L';
    image[3] = 'F';
    image[4] = 2;  // ELFCLASS64
    image[5] = 1;  // ELFDATA2LSB
    image[6] = 1;  // EV_CURRENT
    test_write_le16(image, 18, 62);  // EM_X86_64
    return image;
}

std::vector<std::uint8_t> single_file_tar(
    std::string_view name, std::span<const std::uint8_t> payload) {
    constexpr std::size_t tar_block = 512;
    const auto padded_size = (payload.size() + tar_block - 1) & ~(tar_block - 1);
    std::vector<std::uint8_t> tar(tar_block + padded_size + tar_block * 2, 0);
    std::copy_n(name.begin(), std::min<std::size_t>(name.size(), 100), tar.begin());
    auto write_octal = [&](std::size_t offset, std::size_t width,
                           std::uint64_t value) {
        std::fill_n(tar.begin() + static_cast<std::ptrdiff_t>(offset), width, '0');
        tar[offset + width - 1] = 0;
        for (std::size_t i = offset + width - 1; i-- > offset && value != 0;) {
            tar[i] = static_cast<std::uint8_t>('0' + (value & 7u));
            value >>= 3;
        }
    };
    write_octal(124, 12, payload.size());
    std::fill_n(tar.begin() + 148, 8, ' ');
    tar[156] = '0';
    std::copy_n("ustar", 5, tar.begin() + 257);
    std::uint64_t checksum = 0;
    for (std::size_t i = 0; i < tar_block; ++i) {
        checksum += tar[i];
    }
    write_octal(148, 8, checksum);
    std::copy(payload.begin(), payload.end(), tar.begin() + tar_block);
    return tar;
}

std::vector<std::uint8_t> synthetic_pcm_wave() {
    constexpr std::size_t frames = 128u << 10;
    std::vector<std::uint8_t> wave(44 + frames * 4, 0);
    wave[0] = 'R'; wave[1] = 'I'; wave[2] = 'F'; wave[3] = 'F';
    test_write_le32(wave, 4, static_cast<std::uint32_t>(wave.size() - 8));
    wave[8] = 'W'; wave[9] = 'A'; wave[10] = 'V'; wave[11] = 'E';
    wave[12] = 'f'; wave[13] = 'm'; wave[14] = 't'; wave[15] = ' ';
    test_write_le32(wave, 16, 16);
    test_write_le16(wave, 20, 1);       // PCM
    test_write_le16(wave, 22, 2);       // stereo
    test_write_le32(wave, 24, 48000);
    test_write_le32(wave, 28, 48000 * 4);
    test_write_le16(wave, 32, 4);       // interleaved frame stride
    test_write_le16(wave, 34, 16);
    wave[36] = 'd'; wave[37] = 'a'; wave[38] = 't'; wave[39] = 'a';
    test_write_le32(wave, 40, static_cast<std::uint32_t>(frames * 4));
    for (std::size_t frame = 0; frame < frames; ++frame) {
        test_write_le16(wave, 44 + frame * 4,
                        static_cast<std::uint16_t>(frame * 3));
        test_write_le16(wave, 46 + frame * 4,
                        static_cast<std::uint16_t>(frame * 5));
    }
    return wave;
}

void test_reversible_transforms_and_v7() {
    auto source = synthetic_x64_image();
    AXIOM_CHECK(axiom::codec::detect_transform_hint(source).transform ==
                axiom::CompressionTransform::x86_branch);
    const auto elf = synthetic_x64_elf();
    AXIOM_CHECK(axiom::codec::detect_transform_hint(elf).transform ==
                axiom::CompressionTransform::x86_branch);
    auto non_x86_elf = elf;
    test_write_le16(non_x86_elf, 18, 183);  // EM_AARCH64
    AXIOM_CHECK(axiom::codec::detect_transform_hint(non_x86_elf).transform ==
                axiom::CompressionTransform::none);
    std::vector<axiom::CompressionTransformRange> ranges{
        {axiom::CompressionTransform::x86_branch, 512,
         static_cast<std::uint64_t>(source.size() - 512), 512, 0},
    };
    const auto normalized = axiom::codec::normalize_transform_ranges(ranges, source.size());
    const auto metadata = axiom::codec::serialize_transform_ranges(normalized);
    const auto decoded_ranges =
        axiom::codec::deserialize_transform_ranges(metadata, source.size());
    AXIOM_CHECK(decoded_ranges.size() == 1);
    bool rejected_impossible_count = false;
    try {
        // A fuzzed v8 header used this four-byte count with no possible range
        // records. It must fail as format data before attempting reserve().
        const std::vector<std::uint8_t> impossible_count{0xff, 0xff, 0xff, 0x47};
        (void)axiom::codec::deserialize_transform_ranges(
            impossible_count, std::numeric_limits<std::uint64_t>::max());
    } catch (const axiom::FormatError&) {
        rejected_impossible_count = true;
    }
    AXIOM_CHECK(rejected_impossible_count);
    auto transformed = axiom::codec::apply_transform_ranges(source, decoded_ranges);
    AXIOM_CHECK(transformed != source);
    axiom::codec::inverse_transform_ranges(transformed, decoded_ranges);
    AXIOM_CHECK(transformed == source);

    std::vector<std::uint8_t> delta_source(32u << 10);
    for (std::size_t i = 0; i < delta_source.size(); ++i) {
        delta_source[i] = static_cast<std::uint8_t>((i / 4 + (i % 4) * 17) & 0xff);
    }
    const std::vector<axiom::CompressionTransformRange> delta_ranges{
        {axiom::CompressionTransform::delta, 0,
         static_cast<std::uint64_t>(delta_source.size()), 0, 4},
    };
    auto delta = axiom::codec::apply_transform_ranges(delta_source, delta_ranges);
    AXIOM_CHECK(delta != delta_source);
    axiom::codec::inverse_transform_ranges(delta, delta_ranges);
    AXIOM_CHECK(delta == delta_source);

    // A smooth 512-sample-wide 16-bit field should select the v7 numeric
    // predictor without relying on its file name. The transform combines a 2D
    // predictor, signed-residual zigzag, and byte-plane shuffling.
    constexpr std::size_t numeric_width = 512;
    constexpr std::size_t numeric_height = 512;
    std::vector<std::uint8_t> numeric(numeric_width * numeric_height * 2);
    for (std::size_t y = 0; y < numeric_height; ++y) {
        for (std::size_t x = 0; x < numeric_width; ++x) {
            test_write_le16(numeric, (y * numeric_width + x) * 2,
                            static_cast<std::uint16_t>(y * 17 + x * 11 +
                                                       ((x ^ y) & 3)));
        }
    }
    const std::vector<axiom::CompressionTransformRange> numeric_ranges{{
        axiom::CompressionTransform::word16_predict, 0,
        static_cast<std::uint64_t>(numeric.size()), 0, 9}};
    auto predicted = axiom::codec::apply_transform_ranges(numeric, numeric_ranges);
    AXIOM_CHECK(predicted != numeric);
    axiom::codec::inverse_transform_ranges(predicted, numeric_ranges);
    AXIOM_CHECK(predicted == numeric);
    const auto raw_numeric_ranges =
        axiom::codec::detect_transform_ranges(numeric);
    AXIOM_CHECK(raw_numeric_ranges.size() == 1);
    AXIOM_CHECK(raw_numeric_ranges[0].transform ==
                axiom::CompressionTransform::word16_predict);
    AXIOM_CHECK(raw_numeric_ranges[0].offset == 0);
    AXIOM_CHECK(raw_numeric_ranges[0].size == numeric.size());

    // The direct-stream detector also looks through validated POSIX tar headers
    // so a benchmark tar receives the same per-file filters as an AXAR input.
    constexpr std::size_t tar_block = 512;
    const auto tar = single_file_tar("image.raw", numeric);
    const auto tar_ranges = axiom::codec::detect_transform_ranges(tar);
    AXIOM_CHECK(tar_ranges.size() == 1);
    AXIOM_CHECK(tar_ranges[0].transform ==
                axiom::CompressionTransform::word16_predict);
    AXIOM_CHECK(tar_ranges[0].offset == tar_block);
    AXIOM_CHECK(tar_ranges[0].size == numeric.size());

    const auto inner_tar = single_file_tar("libsample.so", elf);
    const auto nested_tar = single_file_tar("mozilla.tar", inner_tar);
    const auto nested_ranges = axiom::codec::detect_transform_ranges(nested_tar);
    AXIOM_CHECK(nested_ranges.size() == 1);
    AXIOM_CHECK(nested_ranges[0].transform ==
                axiom::CompressionTransform::x86_branch);
    AXIOM_CHECK(nested_ranges[0].offset == tar_block * 2);
    AXIOM_CHECK(nested_ranges[0].size == elf.size());
    auto nested_filtered =
        axiom::codec::apply_transform_ranges(nested_tar, nested_ranges);
    AXIOM_CHECK(nested_filtered != nested_tar);
    axiom::codec::inverse_transform_ranges(nested_filtered, nested_ranges);
    AXIOM_CHECK(nested_filtered == nested_tar);

    axiom::CompressionOptions options;
    options.thread_count = 1;
    options.block_size = 1u << 20;
    const auto filtered = axiom::compress(source, options);
    options.enable_file_filters = false;
    const auto plain = axiom::compress(source, options);
    AXIOM_CHECK(test_read_le16(filtered, 8) == 9);
    AXIOM_CHECK((filtered[11] & 1u) != 0);
    AXIOM_CHECK(test_read_le32(filtered, 32) != 0);
    AXIOM_CHECK(filtered.size() < plain.size());
    AXIOM_CHECK(axiom::decompress(filtered) == source);

    // A useful transformed file can occupy only a small middle range of a large
    // solid block. The trial must sample that range instead of missing it while
    // sampling unrelated bytes from the block.
    std::vector<std::uint8_t> sparse_block(8u << 20);
    std::uint32_t noise = 0x12345678u;
    for (auto& byte : sparse_block) {
        noise = noise * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(noise >> 24);
    }
    constexpr std::size_t sparse_offset = (3u << 20) + (256u << 10);
    std::copy(source.begin(), source.end(), sparse_block.begin() + sparse_offset);
    axiom::CompressionOptions sparse_options;
    sparse_options.thread_count = 1;
    sparse_options.transform_ranges = {{
        axiom::CompressionTransform::x86_branch,
        sparse_offset,
        static_cast<std::uint64_t>(source.size()),
        0,
        0,
    }};
    const auto sparse_filtered = axiom::compress(sparse_block, sparse_options);
    AXIOM_CHECK((sparse_filtered[11] & 1u) != 0);
    AXIOM_CHECK(axiom::decompress(sparse_filtered) == sparse_block);

    const auto wave = synthetic_pcm_wave();
    axiom::CompressionOptions wave_options;
    wave_options.thread_count = 1;
    const auto filtered_wave = axiom::compress(wave, wave_options);
    wave_options.enable_file_filters = false;
    const auto plain_wave = axiom::compress(wave, wave_options);
    AXIOM_CHECK((filtered_wave[11] & 1u) != 0);
    AXIOM_CHECK(filtered_wave.size() < plain_wave.size());
    AXIOM_CHECK(axiom::decompress(filtered_wave) == wave);

    auto bad_flag = filtered;
    bad_flag[11] = 0;
    expect_throws([&] { (void)axiom::decompress(bad_flag); });
    auto bad_size = filtered;
    test_write_le32(bad_size, 32, 0xffffffffu);
    expect_throws([&] { (void)axiom::decompress(bad_size); });
    auto bad_transform = filtered;
    bad_transform[37] = 0xff;  // metadata starts with count, then transform id
    expect_throws([&] { (void)axiom::decompress(bad_transform); });

    // Version 4 used the same 32-byte fixed header without the v5 metadata-size
    // field. New decoders continue to accept a canonical legacy stream.
    auto legacy = plain;
    AXIOM_CHECK(legacy[11] == 0 && test_read_le32(legacy, 32) == 0);
    legacy.erase(legacy.begin() + 32, legacy.begin() + 36);
    test_write_le16(legacy, 8, 4);
    AXIOM_CHECK(axiom::decompress(legacy) == source);

    // Version 5 has the same extended header as v6/v7/v8/v9. Keep accepting its
    // original codec set while reserving newer block codecs for later streams.
    axiom::CompressionOptions store_options;
    store_options.force_store = true;
    auto previous = axiom::compress(source, store_options);
    test_write_le16(previous, 8, 5);
    AXIOM_CHECK(axiom::decompress(previous) == source);
    test_write_le16(previous, 8, 8);
    AXIOM_CHECK(axiom::decompress(previous) == source);

    const std::vector<axiom::CompressionTransformRange> overlapping{
        {axiom::CompressionTransform::delta, 0, 8192, 0, 1},
        {axiom::CompressionTransform::delta, 4096, 8192, 0, 1},
    };
    expect_throws([&] {
        (void)axiom::codec::normalize_transform_ranges(overlapping, 16384);
    });
}

void test_filtered_axar_roundtrip() {
    const auto root = make_temp_dir();
    const auto executable_one = root / "one.exe";
    const auto executable_two = root / "two.dll";
    const auto text_path = root / "notes.txt";
    auto second_image = synthetic_x64_image();
    second_image[0x100] ^= 0x5a;
    write_all(executable_one, synthetic_x64_image());
    write_all(executable_two, second_image);
    write_all(text_path, bytes_from_string(std::string(96u << 10, 'T')));

    axiom::CompressionOptions options;
    options.thread_count = 1;
    options.block_size = 4u << 20;
    options.auto_block_size_for_threads = false;
    const auto filtered_archive = root / "filtered.axar";
    const auto plain_archive = root / "plain.axar";
    axiom::create_archive({executable_one, text_path, executable_two},
                          filtered_archive, options);
    options.enable_file_filters = false;
    axiom::create_archive({executable_one, text_path, executable_two},
                          plain_archive, options);
    AXIOM_CHECK(fs::file_size(filtered_archive) < fs::file_size(plain_archive));
    axiom::test_archive(filtered_archive);

    axiom::CompressionEstimateOptions estimate_options;
    estimate_options.compression = options;
    estimate_options.compression.enable_file_filters = true;
    estimate_options.sample_budget = 1u << 20;
    estimate_options.sample_chunk_size = 256u << 10;
    estimate_options.time_budget = std::chrono::seconds(10);
    const auto filtered_estimate =
        axiom::estimate_compression({executable_one}, estimate_options);
    estimate_options.compression.enable_file_filters = false;
    const auto plain_estimate =
        axiom::estimate_compression({executable_one}, estimate_options);
    AXIOM_CHECK(filtered_estimate.estimated_archive_bytes <
                plain_estimate.estimated_archive_bytes);

    const auto destination = root / "out";
    axiom::ExtractOptions extraction;
    extraction.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
    axiom::extract_archive(filtered_archive, destination, extraction);
    AXIOM_CHECK(read_all(destination / "one.exe") == read_all(executable_one));
    AXIOM_CHECK(read_all(destination / "two.dll") == read_all(executable_two));
    AXIOM_CHECK(read_all(destination / "notes.txt") == read_all(text_path));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_roundtrip() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src / "sub" / "deep");
    fs::create_directories(src / "emptydir");

    const auto text = bytes_from_string(std::string("hello world\n") + std::string(5000, 'a'));
    std::vector<std::uint8_t> binary(40000);
    for (std::size_t i = 0; i < binary.size(); ++i) {
        binary[i] = static_cast<std::uint8_t>((i * 37 + (i >> 6)) & 0xFF);
    }
    write_all(src / "readme.txt", text);
    write_all(src / "sub" / "data.bin", binary);
    write_all(src / "sub" / "deep" / "note.md", bytes_from_string("# note\n"));
    write_all(src / "empty.dat", {});
    axiom::CompressionOptions options;
    options.block_size = 16 * 1024;  // small, to force the big file to span blocks

    // The sequential writer emits a directly readable AXAR without seeking back
    // to patch its header. This is the library-level equivalent of `axiomc a -`.
    std::ostringstream stream_output(std::ios::out | std::ios::binary);
    axiom::create_archive_to_stream(stream_output, {src}, options);
    const auto stream_archive = root / "stream.axar";
    const auto stream_bytes = stream_output.str();
    write_all(stream_archive, std::vector<std::uint8_t>(
        stream_bytes.begin(), stream_bytes.end()));
    axiom::test_archive(stream_archive);

    const auto archive = root / "out.axar";
    axiom::create_archive({src}, archive, options);

    const auto entries = axiom::list_archive(archive);
    // 4 directories (src, src/sub, src/sub/deep, src/emptydir) + 4 files.
    AXIOM_CHECK(entries.size() == 8);
    axiom::test_archive(archive);

    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});

    AXIOM_CHECK(read_all(dest / "src" / "readme.txt") == text);
    AXIOM_CHECK(read_all(dest / "src" / "sub" / "data.bin") == binary);
    AXIOM_CHECK(read_all(dest / "src" / "sub" / "deep" / "note.md") == bytes_from_string("# note\n"));
    AXIOM_CHECK(fs::exists(dest / "src" / "empty.dat"));
    AXIOM_CHECK(fs::file_size(dest / "src" / "empty.dat") == 0);
    AXIOM_CHECK(fs::is_directory(dest / "src" / "emptydir"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_external_codec_axar_roundtrip() {
    const auto root = make_temp_dir();
    const auto source = root / "codec.txt";
    const auto original = bytes_from_string(
        std::string(1u << 20, 'A') + std::string(1u << 20, 'B'));
    write_all(source, original);

    constexpr std::array methods{
        axiom::CompressionMethod::zstandard,
        axiom::CompressionMethod::lzma2,
        axiom::CompressionMethod::deflate,
    };
    for (std::size_t index = 0; index < methods.size(); ++index) {
        axiom::CompressionOptions options;
        options.method = methods[index];
        options.block_size = 256u << 10;
        options.thread_count = 1;
        const auto archive =
            root / ("external-" + std::to_string(index) + ".axar");
        axiom::create_archive({source}, archive, options);
        axiom::test_archive(archive);
        const auto destination =
            root / ("out-" + std::to_string(index));
        axiom::extract_archive(archive, destination, {});
        AXIOM_CHECK(read_all(destination / source.filename()) == original);
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_large_lzma2_solid_profile() {
    const auto root = make_temp_dir();
    const auto source = root / "large-profile.bin";
    std::vector<std::uint8_t> original(2u << 20);
    for (std::size_t index = 0; index < original.size(); ++index) {
        original[index] = static_cast<std::uint8_t>(
            ((index / 4096) * 17 + (index % 257)) & 0xFFu);
    }
    write_all(source, original);

    axiom::CompressionOptions options;
    options.method = axiom::CompressionMethod::lzma2;
    options.codec_level = 1;
    options.lzma_dictionary_size = axiom::kMaxLzmaDictionarySize;
    options.lzma_fast_bytes = 32;
    options.thread_count = 1;
    options.auto_block_size_for_threads = false;
    options.enable_file_filters = false;
    options.block_size = std::size_t{8} << 30;

    const auto archive = root / "large-profile.axar";
    axiom::create_archive({source}, archive, options);
    const auto archive_bytes = read_all(archive);
    AXIOM_CHECK(test_read_le16(archive_bytes, 8) == 5);
    AXIOM_CHECK((test_read_le16(archive_bytes, 10) & 0x0040u) != 0);
    const auto external_header = find_bytes(archive_bytes, "AXEC");
    AXIOM_CHECK(test_read_le32(archive_bytes, external_header + 8) ==
                std::numeric_limits<std::uint32_t>::max());
    const auto entries = axiom::list_archive(archive);
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
        return entry.path == "large-profile.bin" && !entry.subframes.empty();
    }));
    axiom::test_archive(archive);

    const auto selected = root / "selected";
    axiom::extract_entries(archive, {"large-profile.bin"}, selected, {});
    AXIOM_CHECK(read_all(selected / "large-profile.bin") == original);

    // Repacking must be able to read the streamed profile and preserve it when
    // the large solid-block option remains selected.
    axiom::repack_archive(archive, options);
    AXIOM_CHECK((test_read_le16(read_all(archive), 10) & 0x0040u) != 0);
    axiom::test_archive(archive);

    // A normal-size repack is an explicit conversion back to the legacy
    // profile; it must not leave a stale required feature flag behind.
    auto normal_repack = options;
    normal_repack.block_size = 4u << 20;
    axiom::repack_archive(archive, normal_repack);
    AXIOM_CHECK((test_read_le16(read_all(archive), 10) & 0x0040u) == 0);
    axiom::test_archive(archive);

    std::ostringstream stream_output(std::ios::out | std::ios::binary);
    axiom::create_archive_to_stream(stream_output, {source}, options);
    const auto stream_archive = root / "large-profile-stream.axar";
    const auto stream_bytes = stream_output.str();
    write_all(stream_archive, std::vector<std::uint8_t>(
        stream_bytes.begin(), stream_bytes.end()));
    AXIOM_CHECK((test_read_le16(read_all(stream_archive), 10) & 0x0040u) != 0);
    axiom::test_archive(stream_archive);

    auto invalid_method = options;
    invalid_method.method = axiom::CompressionMethod::zstandard;
    expect_throws([&] {
        axiom::create_archive({source}, root / "invalid-method.axar", invalid_method);
    });
    auto encrypted = options;
    encrypted.password = "not supported in this profile";
    expect_throws([&] {
        axiom::create_archive({source}, root / "invalid-encryption.axar", encrypted);
    });
    auto recovery = options;
    recovery.recovery_percent = 1;
    expect_throws([&] {
        axiom::create_archive({source}, root / "invalid-recovery.axar", recovery);
    });

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_provider_layer() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "file.txt", bytes_from_string("provider extraction"));

    const auto archive = root / "provider.AXAR";
    axiom::create_archive({src}, archive, {});

    const auto formats = axiom::supported_archive_formats();
    AXIOM_CHECK(!formats.empty());
    AXIOM_CHECK(formats.front().id == "axar");

    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    AXIOM_CHECK(axiom::archive_provider_for_contents(archive) == provider);
    AXIOM_CHECK(provider->info().native);
    AXIOM_CHECK(axiom::is_supported_archive(archive));
    AXIOM_CHECK(axiom::is_native_archive(archive));
    AXIOM_CHECK(!axiom::is_supported_archive(root / "not.unsupported"));

    const auto capabilities = provider->capabilities(archive);
    AXIOM_CHECK(capabilities.list);
    AXIOM_CHECK(capabilities.extract);
    AXIOM_CHECK(capabilities.test);
    AXIOM_CHECK(capabilities.create);
    AXIOM_CHECK(capabilities.packed_sizes);
    AXIOM_CHECK(capabilities.selective_extract);
    AXIOM_CHECK(capabilities.update);
    AXIOM_CHECK(capabilities.comments);
    AXIOM_CHECK(capabilities.sfx);
    AXIOM_CHECK(!capabilities.encrypted);
    AXIOM_CHECK(!capabilities.directory_encrypted);

    // Capability queries must not throw for archives that do not exist yet
    // (the GUI probes the target path before creating a new archive) and must
    // still allow creation; archive-state flags stay at their defaults.
    {
        const auto missing_axar = root / "missing" / "new.axar";
        const auto* missing_provider = axiom::archive_provider_for_path(missing_axar);
        AXIOM_CHECK(missing_provider != nullptr);
        AXIOM_CHECK(axiom::archive_provider_for_contents(missing_axar) == nullptr);
        const auto missing_capabilities = missing_provider->capabilities(missing_axar);
        AXIOM_CHECK(missing_capabilities.create);
        AXIOM_CHECK(missing_capabilities.update);
        AXIOM_CHECK(!missing_capabilities.encrypted);
        AXIOM_CHECK(!missing_capabilities.locked);
        AXIOM_CHECK(!missing_capabilities.directory_encrypted);

        const auto missing_zip = root / "missing" / "new.zip";
        const auto* zip_provider = axiom::archive_provider_for_path(missing_zip);
        AXIOM_CHECK(zip_provider != nullptr);
        const auto zip_capabilities = zip_provider->capabilities(missing_zip);
        AXIOM_CHECK(zip_capabilities.create);
        AXIOM_CHECK(!zip_capabilities.encrypted);
    }

    // Content detection is extension-independent and never promotes a filename
    // alone. The GUI tree uses this distinction for its expandable archive nodes.
    {
        const auto renamed = root / "renamed-archive.data";
        fs::copy_file(archive, renamed);
        const auto* renamed_provider = axiom::archive_provider_for_contents(renamed);
        AXIOM_CHECK(renamed_provider != nullptr);
        AXIOM_CHECK(renamed_provider->info().format == axiom::ArchiveFormat::axar);

        const auto fake_zip = root / "ordinary-file.zip";
        write_all(fake_zip, bytes_from_string("not an archive"));
        AXIOM_CHECK(axiom::archive_provider_for_contents(fake_zip) == nullptr);
        AXIOM_CHECK(axiom::archive_provider_for_path(fake_zip) != nullptr);
    }

    const auto entries = provider->list(archive);
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(), [](const axiom::ArchiveEntry& entry) {
        return entry.path == "src/file.txt" &&
               entry.packed_size.has_value() &&
               entry.packed_size_estimated;
    }));
    provider->test(archive);

    const auto selected = root / "selected";
    provider->extract_selected(archive, {"src/file.txt"}, selected, {});
    AXIOM_CHECK(read_all(selected / "src" / "file.txt") == bytes_from_string("provider extraction"));

    const auto full = root / "full";
    provider->extract_all(archive, full, {});
    AXIOM_CHECK(read_all(full / "src" / "file.txt") == bytes_from_string("provider extraction"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void create_test_zip_archive(const fs::path& archive) {
    mz_zip_archive zip{};
    mz_zip_zero_struct(&zip);
    AXIOM_CHECK(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));

    const char* first = "zip provider extraction";
    const char* second = "nested zip payload";
    AXIOM_CHECK(mz_zip_writer_add_mem(&zip, "folder/file.txt", first,
                                      std::strlen(first), MZ_BEST_COMPRESSION));
    AXIOM_CHECK(mz_zip_writer_add_mem(&zip, "folder/sub/data.bin", second,
                                      std::strlen(second), MZ_BEST_SPEED));
    AXIOM_CHECK(mz_zip_writer_finalize_archive(&zip));
    AXIOM_CHECK(mz_zip_writer_end(&zip));
}

void test_zip_provider_layer() {
    const auto root = make_temp_dir();
    const auto archive = root / "sample.ZIP";
    create_test_zip_archive(archive);

    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    AXIOM_CHECK(provider->info().format == axiom::ArchiveFormat::zip);
    AXIOM_CHECK(provider->info().id == "zip");
    AXIOM_CHECK(!provider->info().native);
    AXIOM_CHECK(axiom::is_supported_archive(archive));
    AXIOM_CHECK(!axiom::is_native_archive(archive));

    const auto capabilities = provider->capabilities(archive);
    AXIOM_CHECK(capabilities.list);
    AXIOM_CHECK(capabilities.extract);
    AXIOM_CHECK(capabilities.test);
    AXIOM_CHECK(capabilities.selective_extract);
    AXIOM_CHECK(capabilities.packed_sizes);
    AXIOM_CHECK(capabilities.create);
    AXIOM_CHECK(capabilities.update);
    AXIOM_CHECK(capabilities.delete_entries);
    AXIOM_CHECK(capabilities.move_entries);
    AXIOM_CHECK(capabilities.sfx);

    const auto entries = provider->list(archive);
    AXIOM_CHECK(entries.size() == 2);
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(), [](const axiom::ArchiveEntry& entry) {
        return entry.path == "folder/file.txt" && !entry.is_directory &&
               entry.size == std::strlen("zip provider extraction") &&
               entry.packed_size.has_value();
    }));
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(), [](const axiom::ArchiveEntry& entry) {
        return entry.path == "folder/sub/data.bin" && !entry.is_directory &&
               entry.size == std::strlen("nested zip payload") &&
               entry.packed_size.has_value();
    }));

    provider->test(archive);

    const auto selected = root / "selected";
    provider->extract_selected(archive, {"folder/file.txt"}, selected, {});
    AXIOM_CHECK(read_all(selected / "folder" / "file.txt") ==
                bytes_from_string("zip provider extraction"));
    AXIOM_CHECK(!fs::exists(selected / "folder" / "sub" / "data.bin"));

    const auto full = root / "full";
    provider->extract_all(archive, full, {});
    AXIOM_CHECK(read_all(full / "folder" / "file.txt") ==
                bytes_from_string("zip provider extraction"));
    AXIOM_CHECK(read_all(full / "folder" / "sub" / "data.bin") ==
                bytes_from_string("nested zip payload"));

    const auto source = root / "source";
    fs::create_directories(source / "nested");
    write_all(source / "alpha.txt", bytes_from_string("alpha v1"));
    write_all(source / "nested" / "beta.txt", bytes_from_string("beta"));
    const auto writable = root / "writable.zip";
    provider->create({source}, writable, {});
    const auto writable_capabilities = provider->capabilities(writable);
    AXIOM_CHECK(writable_capabilities.can_create_volumes);
    AXIOM_CHECK(!writable_capabilities.is_multi_volume);
    const auto created_out = root / "created";
    provider->extract_all(writable, created_out, {});
    AXIOM_CHECK(read_all(created_out / "source" / "alpha.txt") ==
                bytes_from_string("alpha v1"));
    AXIOM_CHECK(read_all(created_out / "source" / "nested" / "beta.txt") ==
                bytes_from_string("beta"));

#if defined(_WIN32)
    const auto split_zip = root / "split.zip";
    fs::copy_file(writable, split_zip);
    axiom::create_zip_volumes(split_zip, 200);
    AXIOM_CHECK(fs::exists(root / "split.z01"));
    AXIOM_CHECK(axiom::archive_provider_for_path(root / "split.z01") == provider);
    AXIOM_CHECK(provider->list(root / "split.z01").size() >= 2);
    const auto split_capabilities = provider->capabilities(split_zip);
    AXIOM_CHECK(split_capabilities.list);
    AXIOM_CHECK(split_capabilities.extract);
    AXIOM_CHECK(split_capabilities.is_multi_volume);
    AXIOM_CHECK(!split_capabilities.can_create_volumes);
    AXIOM_CHECK(!split_capabilities.update);
    AXIOM_CHECK(!split_capabilities.delete_entries);

    // Cancellation must leave every member of an existing set byte-identical.
    const auto z01_before = read_all(root / "split.z01");
    const auto final_before = read_all(split_zip);
    auto cancelled_split = std::make_shared<axiom::OperationControl>();
    cancelled_split->request_cancel();
    expect_throws([&] {
        axiom::create_zip_volumes(split_zip, 160, cancelled_split);
    });
    AXIOM_CHECK(read_all(root / "split.z01") == z01_before);
    AXIOM_CHECK(read_all(split_zip) == final_before);

    // Cancellation also applies while the direct split reader is moving
    // between disks; no complete temporary ZIP is created.
    axiom::DecompressionOptions cancelled_test_options;
    cancelled_test_options.operation = std::make_shared<axiom::OperationControl>();
    cancelled_test_options.operation->request_cancel();
    expect_throws([&] { provider->test(split_zip, cancelled_test_options); });

    // Even an incomplete set must remain identified as multi-volume/read-only;
    // a failed direct open must not fall back to editable ZIP capabilities.
    fs::remove(root / "split.z01");
    const auto incomplete_capabilities = provider->capabilities(split_zip);
    AXIOM_CHECK(incomplete_capabilities.is_multi_volume);
    AXIOM_CHECK(!incomplete_capabilities.can_create_volumes);
    AXIOM_CHECK(!incomplete_capabilities.update);
    write_all(root / "split.z01", z01_before);

    // Opening a numbered member without the final .zip must fail clearly and
    // must not advertise ordinary editable-ZIP capabilities.
    const auto saved_final = root / "split-final.saved";
    fs::rename(split_zip, saved_final);
    const auto missing_final_capabilities = provider->capabilities(root / "split.z01");
    AXIOM_CHECK(missing_final_capabilities.is_multi_volume);
    AXIOM_CHECK(!missing_final_capabilities.can_create_volumes);
    AXIOM_CHECK(!missing_final_capabilities.update);
    expect_throws([&] { (void)provider->list(root / "split.z01"); });
    fs::rename(saved_final, split_zip);

    // Re-splitting an existing standard set exercises the staged multi-file
    // swap; the previous set remains the source until the new set is complete.
    axiom::create_zip_volumes(split_zip, 240);
    AXIOM_CHECK(fs::exists(root / "split.z01"));
    AXIOM_CHECK(provider->capabilities(split_zip).is_multi_volume);
    const auto split_out = root / "split-out";
    provider->test(split_zip);
    provider->extract_all(split_zip, split_out, {});
    AXIOM_CHECK(read_all(split_out / "source" / "alpha.txt") ==
                bytes_from_string("alpha v1"));
    AXIOM_CHECK(read_all(split_out / "source" / "nested" / "beta.txt") ==
                bytes_from_string("beta"));
    if (const auto seven_zip = bundled_7z_for_tests()) {
        const auto interoperability_out = root / "split-7z-out";
        fs::create_directories(interoperability_out);
        const std::wstring command = L"call \"" + seven_zip->wstring() +
            L"\" x -y -o\"" + interoperability_out.wstring() + L"\" \"" +
            split_zip.wstring() + L"\" >nul 2>nul";
        AXIOM_CHECK(_wsystem(command.c_str()) == 0);
        AXIOM_CHECK(read_all(interoperability_out / "source" / "alpha.txt") ==
                    bytes_from_string("alpha v1"));
        AXIOM_CHECK(read_all(interoperability_out / "source" / "nested" / "beta.txt") ==
                    bytes_from_string("beta"));
    }
#endif


    const auto extra = root / "extra.txt";
    write_all(extra, bytes_from_string("extra payload"));
    provider->add_mapped({axiom::ArchiveInput{extra, "source/extra.txt"}}, writable, {});
    const auto added_out = root / "added";
    provider->extract_all(writable, added_out, {});
    AXIOM_CHECK(read_all(added_out / "source" / "extra.txt") ==
                bytes_from_string("extra payload"));

    write_all(source / "alpha.txt", bytes_from_string("alpha v2"));
    std::error_code time_error;
    fs::last_write_time(source / "alpha.txt",
                        fs::file_time_type::clock::now() + std::chrono::seconds(5),
                        time_error);
    provider->update({source}, writable, {}, false);
    const auto updated_out = root / "updated";
    provider->extract_all(writable, updated_out, {});
    AXIOM_CHECK(read_all(updated_out / "source" / "alpha.txt") ==
                bytes_from_string("alpha v2"));

    provider->move_entries(writable, {axiom::ArchiveMove{"source/nested", "source/moved"}}, {});
    const auto moved_out = root / "moved";
    provider->extract_all(writable, moved_out, {});
    AXIOM_CHECK(read_all(moved_out / "source" / "moved" / "beta.txt") ==
                bytes_from_string("beta"));
    AXIOM_CHECK(!fs::exists(moved_out / "source" / "nested" / "beta.txt"));

    provider->delete_entries(writable, {"source/moved"}, {});
    const auto deleted_out = root / "deleted";
    provider->extract_all(writable, deleted_out, {});
    AXIOM_CHECK(read_all(deleted_out / "source" / "alpha.txt") ==
                bytes_from_string("alpha v2"));
    AXIOM_CHECK(!fs::exists(deleted_out / "source" / "moved" / "beta.txt"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_benchmark_statistics() {
    using axiom::core::BenchmarkSample;
    const std::array<BenchmarkSample, 5> stable{{
        {1000, 1.00, 2.00},
        {1000, 1.01, 2.02},
        {1000, 0.99, 1.98},
        {1000, 1.00, 2.00},
        {1000, 4.00, 2.00},  // One interrupted/noisy pass must not own the result.
    }};
    const auto summary = axiom::core::summarize_benchmark_samples(stable);
    AXIOM_CHECK(summary.sample_count == stable.size());
    AXIOM_CHECK(std::abs(summary.median_bytes_per_second - 1000.0) < 0.001);
    AXIOM_CHECK(std::abs(summary.median_active_cores - 2.0) < 0.001);
    AXIOM_CHECK(summary.robust_spread_percent < 2.0);
    AXIOM_CHECK(axiom::core::benchmark_samples_stable(stable));

    const std::array<BenchmarkSample, 4> too_few{{
        {1000, 1.0, 1.0}, {1000, 1.0, 1.0},
        {1000, 1.0, 1.0}, {1000, 1.0, 1.0},
    }};
    AXIOM_CHECK(!axiom::core::benchmark_samples_stable(too_few));
    const std::array<BenchmarkSample, 5> variable{{
        {1000, 0.5, 1.0}, {1000, 0.7, 1.0}, {1000, 1.0, 1.0},
        {1000, 1.3, 1.0}, {1000, 1.5, 1.0},
    }};
    AXIOM_CHECK(!axiom::core::benchmark_samples_stable(variable));

    AXIOM_CHECK(axiom::core::calibrated_benchmark_iterations(0.25, 2.0, 64) == 8);
    AXIOM_CHECK(axiom::core::calibrated_benchmark_iterations(3.0, 2.0, 64) == 1);
    AXIOM_CHECK(axiom::core::calibrated_benchmark_iterations(0.001, 2.0, 64) == 64);
    AXIOM_CHECK(axiom::core::calibrated_benchmark_iterations(0.0, 2.0, 64) == 1);
    AXIOM_CHECK(axiom::core::calibrated_benchmark_iterations(1.0, 2.0, 0) == 0);
}

void test_zip_direct_split_creation() {
    const auto root = make_temp_dir();
    const auto source = root / "direct-source.bin";
    std::vector<std::uint8_t> payload(2u << 20);
    std::uint32_t state = 0x51a7f00du;
    std::generate(payload.begin(), payload.end(), [&] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return static_cast<std::uint8_t>(state);
    });
    write_all(source, payload);

    const auto archive = root / "direct.zip";
    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    axiom::ArchiveCreateRequest request;
    request.inputs = {source};
    request.archive_path = archive;
    request.output.volume_size = 64u << 10;
    provider->create(request);

    AXIOM_CHECK(fs::exists(root / "direct.z01"));
    const auto opened = provider->open(archive);
    AXIOM_CHECK(opened.capabilities.is_multi_volume);
    AXIOM_CHECK(!opened.capabilities.update);
    AXIOM_CHECK(opened.entries.size() == 1);
    AXIOM_CHECK(opened.entries.front().path == "direct-source.bin");
    provider->test(archive);
    const auto output = root / "direct-output";
    provider->extract_all(archive, output, {});
    AXIOM_CHECK(read_all(output / "direct-source.bin") == payload);

#if defined(_WIN32)
    // Confirm that the direct writer emits a standard split set consumable by
    // another implementation, rather than merely one our reader accepts.
    if (const auto seven_zip = bundled_7z_for_tests()) {
        const auto interoperability_out = root / "direct-7z-output";
        fs::create_directories(interoperability_out);
        const std::wstring command = L"call \"" + seven_zip->wstring() +
            L"\" x -y -o\"" + interoperability_out.wstring() + L"\" \"" +
            archive.wstring() + L"\" >nul 2>nul";
        AXIOM_CHECK(_wsystem(command.c_str()) == 0);
        AXIOM_CHECK(read_all(interoperability_out / "direct-source.bin") == payload);
    }
#endif

    const auto snapshot_set = [&](const fs::path& final_path) {
        std::map<std::wstring, std::vector<std::uint8_t>> files;
        for (const auto& item : fs::directory_iterator(final_path.parent_path())) {
            if (!item.is_regular_file()) continue;
            const auto extension = item.path().extension().wstring();
            const bool numbered = item.path().stem() == final_path.stem() &&
                extension.size() >= 3 &&
                (extension[1] == L'z' || extension[1] == L'Z') &&
                std::all_of(extension.begin() + 2, extension.end(),
                            [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
            if (item.path() == final_path || numbered) {
                files.emplace(item.path().filename().wstring(), read_all(item.path()));
            }
        }
        return files;
    };

    const auto before_cancel = snapshot_set(archive);
    write_all(source, std::vector<std::uint8_t>(payload.size(), 0x5a));
    request.options.operation = std::make_shared<axiom::OperationControl>();
    // The control owns this callback, so the callback may not own the control: a
    // shared_ptr here is a cycle that nothing ever frees (LeakSanitizer reports it).
    request.options.operation->set_progress_callback(
        [weak = std::weak_ptr<axiom::OperationControl>(request.options.operation)](
            const axiom::OperationProgress& progress) {
            if (progress.stage == axiom::OperationStage::compressing &&
                progress.completed_bytes != 0) {
                if (const auto operation = weak.lock()) operation->request_cancel();
            }
        });
    expect_throws([&] { provider->create(request); });
    AXIOM_CHECK(snapshot_set(archive) == before_cancel);

    write_all(source, payload);
    const auto encrypted_archive = root / "direct-encrypted.zip";
    axiom::ArchiveCreateRequest encrypted = request;
    encrypted.archive_path = encrypted_archive;
    encrypted.options.operation.reset();
    encrypted.options.password = "direct split password";
    provider->create(encrypted);
    AXIOM_CHECK(fs::exists(root / "direct-encrypted.z01"));
    axiom::DecompressionOptions test_options;
    test_options.password = encrypted.options.password;
    provider->test(encrypted_archive, test_options);
    axiom::ExtractOptions extract_options;
    extract_options.password = encrypted.options.password;
    const auto encrypted_output = root / "encrypted-output";
    provider->extract_all(encrypted_archive, encrypted_output, extract_options);
    AXIOM_CHECK(read_all(encrypted_output / "direct-source.bin") == payload);

    axiom::ArchiveCreateRequest too_large = request;
    too_large.archive_path = root / "not-split.zip";
    too_large.options.operation.reset();
    too_large.output.volume_size = 8u << 20;
    expect_throws([&] { provider->create(too_large); });
    AXIOM_CHECK(!fs::exists(too_large.archive_path));

    std::error_code error;
    fs::remove_all(root, error);
}

void test_safe_file_replacement() {
    const auto root = make_temp_dir();
    const auto destination = root / "destination.bin";
    const auto replacement = root / "replacement.bin";
    write_all(destination, bytes_from_string("old bytes"));
    write_all(replacement, bytes_from_string("new bytes"));
    axiom::core::replace_file(replacement, destination, "test file");
    AXIOM_CHECK(read_all(destination) == bytes_from_string("new bytes"));
    AXIOM_CHECK(!fs::exists(replacement));

#if defined(_WIN32)
    write_all(destination, bytes_from_string("preserve me"));
    write_all(replacement, bytes_from_string("must not replace"));
    HANDLE locked = CreateFileW(destination.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    AXIOM_CHECK(locked != INVALID_HANDLE_VALUE);
    expect_throws([&] {
        axiom::core::replace_file(replacement, destination, "locked test file");
    });
    AXIOM_CHECK(read_all(destination) == bytes_from_string("preserve me"));
    AXIOM_CHECK(read_all(replacement) == bytes_from_string("must not replace"));
    CloseHandle(locked);
#endif

    std::error_code ec;
    fs::remove_all(root, ec);
}

#if defined(_WIN32)
void test_skip_unreadable_archive_inputs() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);
    write_all(source / "readable.txt", bytes_from_string("keep this file"));
    const auto blocked = source / "blocked.exe";
    write_all(blocked, bytes_from_string("temporarily unavailable"));

    HANDLE lock = CreateFileW(blocked.c_str(), GENERIC_READ, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    AXIOM_CHECK(lock != INVALID_HANDLE_VALUE);

    axiom::CompressionOptions strict;
    strict.input_open_retries = 0;
    expect_throws([&] { axiom::create_archive({source}, root / "strict.axar", strict); });

    axiom::CompressionOptions tolerant;
    tolerant.skip_unreadable_files = true;
    tolerant.input_open_retries = 0;
    tolerant.operation = std::make_shared<axiom::OperationControl>();

    auto strict_tolerant = tolerant;
    strict_tolerant.strict_metadata = true;
    strict_tolerant.operation = std::make_shared<axiom::OperationControl>();
    expect_throws([&] {
        axiom::create_archive({source}, root / "strict-tolerant.axar", strict_tolerant);
    });

    const auto axar = root / "tolerant.axar";
    axiom::create_archive({source}, axar, tolerant);
    const auto axar_entries = axiom::list_archive(axar);
    AXIOM_CHECK(std::any_of(axar_entries.begin(), axar_entries.end(), [](const auto& entry) {
        return entry.path == "source/readable.txt";
    }));
    AXIOM_CHECK(std::none_of(axar_entries.begin(), axar_entries.end(), [](const auto& entry) {
        return entry.path == "source/blocked.exe";
    }));
    const auto axar_warnings = tolerant.operation->warnings();
    AXIOM_CHECK(axar_warnings.size() == 1);
    AXIOM_CHECK(axar_warnings.front().path == "source/blocked.exe");
    const auto capture_report = axiom::archive_capture_report(axar);
    AXIOM_CHECK(!capture_report.complete);
    AXIOM_CHECK(capture_report.warnings.size() == 1);
    AXIOM_CHECK(capture_report.warnings.front().path == "source/blocked.exe");

    const auto zip = root / "tolerant.zip";
    const auto* zip_provider = axiom::archive_provider_for_path(zip);
    AXIOM_CHECK(zip_provider != nullptr);
    auto zip_options = tolerant;
    zip_options.operation = std::make_shared<axiom::OperationControl>();
    zip_provider->create({source}, zip, zip_options);
    const auto zip_entries = zip_provider->list(zip);
    AXIOM_CHECK(std::any_of(zip_entries.begin(), zip_entries.end(), [](const auto& entry) {
        return entry.path == "source/readable.txt";
    }));
    AXIOM_CHECK(std::none_of(zip_entries.begin(), zip_entries.end(), [](const auto& entry) {
        return entry.path == "source/blocked.exe";
    }));
    AXIOM_CHECK(zip_options.operation->warnings().size() == 1);

    CloseHandle(lock);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// An unelevated user cannot set a file's owner or group, not even to themselves.
// That must not cost the access list, nor raise a warning for every file.
void test_windows_security_descriptor_restore() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);
    const auto file = source / "acl.txt";
    write_all(file, bytes_from_string("explicit access entry"));

    BYTE guests_buffer[SECURITY_MAX_SID_SIZE]{};
    DWORD guests_size = sizeof(guests_buffer);
    AXIOM_CHECK(CreateWellKnownSid(WinBuiltinGuestsSid, nullptr, guests_buffer,
                                   &guests_size) != FALSE);
    const PSID guests = guests_buffer;

    const auto dacl_of = [](const fs::path& path, PSECURITY_DESCRIPTOR& descriptor) {
        PACL dacl = nullptr;
        descriptor = nullptr;
        AXIOM_CHECK(GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
                                          DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                          &dacl, nullptr, &descriptor) == ERROR_SUCCESS);
        return dacl;
    };
    const auto has_explicit_guest_read = [&](const fs::path& path) {
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        const PACL dacl = dacl_of(path, descriptor);
        bool found = false;
        for (DWORD index = 0; dacl != nullptr && index < dacl->AceCount; ++index) {
            void* raw = nullptr;
            if (!GetAce(dacl, index, &raw)) continue;
            const auto* header = static_cast<const ACE_HEADER*>(raw);
            if (header->AceType != ACCESS_ALLOWED_ACE_TYPE ||
                (header->AceFlags & INHERITED_ACE) != 0) {
                continue;
            }
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
            if (EqualSid(const_cast<DWORD*>(&ace->SidStart), guests) &&
                (ace->Mask & FILE_READ_DATA) != 0) {
                found = true;
            }
        }
        if (descriptor != nullptr) LocalFree(descriptor);
        return found;
    };

    {
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        const PACL existing = dacl_of(file, descriptor);
        EXPLICIT_ACCESSW access{};
        access.grfAccessPermissions = FILE_GENERIC_READ;
        access.grfAccessMode = GRANT_ACCESS;
        access.grfInheritance = NO_INHERITANCE;
        access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        access.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
        access.Trustee.ptstrName = static_cast<LPWSTR>(guests);
        PACL updated = nullptr;
        AXIOM_CHECK(SetEntriesInAclW(1, &access, existing, &updated) == ERROR_SUCCESS);
        AXIOM_CHECK(SetNamedSecurityInfoW(const_cast<LPWSTR>(file.c_str()), SE_FILE_OBJECT,
                                          DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                          updated, nullptr) == ERROR_SUCCESS);
        LocalFree(updated);
        if (descriptor != nullptr) LocalFree(descriptor);
    }
    AXIOM_CHECK(has_explicit_guest_read(file));

    const auto archive = root / "acl.axar";
    axiom::create_archive({source}, archive);

    // Extract beneath a folder that grants this user Modify and nothing more, as
    // an ordinary folder outside the user profile does. Full Control (what a temp
    // folder grants) includes WRITE_OWNER and would hide the failure; a file's
    // owner still holds WRITE_DAC implicitly, so the access list can be restored.
    const auto output = root / "output";
    fs::create_directories(output);
    {
        HANDLE token = nullptr;
        AXIOM_CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != FALSE);
        std::vector<std::uint8_t> user_buffer(256);
        DWORD user_size = 0;
        if (!GetTokenInformation(token, TokenUser, user_buffer.data(),
                                 static_cast<DWORD>(user_buffer.size()), &user_size)) {
            user_buffer.resize(user_size);
            AXIOM_CHECK(GetTokenInformation(token, TokenUser, user_buffer.data(),
                                            static_cast<DWORD>(user_buffer.size()),
                                            &user_size) != FALSE);
        }
        CloseHandle(token);
        const PSID user = reinterpret_cast<TOKEN_USER*>(user_buffer.data())->User.Sid;

        EXPLICIT_ACCESSW modify{};
        modify.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE |
            FILE_GENERIC_EXECUTE | DELETE | FILE_DELETE_CHILD;
        modify.grfAccessMode = SET_ACCESS;
        modify.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
        modify.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        modify.Trustee.TrusteeType = TRUSTEE_IS_USER;
        modify.Trustee.ptstrName = static_cast<LPWSTR>(user);
        PACL modify_only = nullptr;
        AXIOM_CHECK(SetEntriesInAclW(1, &modify, nullptr, &modify_only) == ERROR_SUCCESS);
        AXIOM_CHECK(SetNamedSecurityInfoW(
                        const_cast<LPWSTR>(output.c_str()), SE_FILE_OBJECT,
                        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                        nullptr, nullptr, modify_only, nullptr) == ERROR_SUCCESS);
        LocalFree(modify_only);
    }

    axiom::ExtractOptions options;
    options.operation = std::make_shared<axiom::OperationControl>();
    axiom::extract_archive(archive, output, options);
    const auto extracted = output / "source" / "acl.txt";
    AXIOM_CHECK(read_all(extracted) == bytes_from_string("explicit access entry"));
    for (const auto& warning : options.operation->warnings()) {
        AXIOM_CHECK(warning.message.find("security descriptor") == std::string::npos);
    }
    AXIOM_CHECK(has_explicit_guest_read(extracted));

    std::error_code error;
    fs::remove_all(root, error);
}

// The writer's single-handle probe must answer exactly what the separate path
// queries it replaced answered, for every shape of regular file it meets.
void test_source_probe_matches_path_queries() {
    const auto root = make_temp_dir();
    const auto plain = root / "plain.txt";
    write_all(plain, bytes_from_string("plain file content"));

    const auto readonly = root / "readonly.txt";
    write_all(readonly, bytes_from_string("read-only content"));
    AXIOM_CHECK(SetFileAttributesW(readonly.c_str(), FILE_ATTRIBUTE_READONLY) != FALSE);

    const auto linked = root / "linked.txt";
    const auto link = root / "link.txt";
    write_all(linked, bytes_from_string("two names, one file"));
    const bool hardlinked = CreateHardLinkW(link.c_str(), linked.c_str(), nullptr) != FALSE;

    const auto streamed = root / "streamed.txt";
    write_all(streamed, bytes_from_string("host"));
    {
        const std::wstring stream = streamed.wstring() + L":Zone.Identifier";
        const HANDLE handle = CreateFileW(stream.c_str(), GENERIC_WRITE, 0, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
        const char zone[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
        DWORD wrote = 0;
        WriteFile(handle, zone, sizeof(zone) - 1, &wrote, nullptr);
        CloseHandle(handle);
    }

    const auto sparse = root / "sparse.bin";
    bool sparse_made = false;
    {
        const HANDLE handle = CreateFileW(sparse.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                          nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                          nullptr);
        AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
        DWORD returned = 0;
        sparse_made = DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0,
                                      &returned, nullptr) != FALSE;
        LARGE_INTEGER end{};
        end.QuadPart = 1 << 20;
        SetFilePointerEx(handle, end, nullptr, FILE_BEGIN);
        SetEndOfFile(handle);
        CloseHandle(handle);
    }

    std::vector<fs::path> files{plain, readonly, linked, streamed, sparse};
    if (hardlinked) files.push_back(link);
    for (const auto& file : files) {
        const auto probe = axiom::core::probe_source_file(file);
        AXIOM_CHECK(probe.opened);
        const auto meta = axiom::core::capture_metadata(file);
        AXIOM_CHECK(probe.meta.has_windows_attributes == meta.has_windows_attributes);
        AXIOM_CHECK(probe.meta.windows_attributes == meta.windows_attributes);
        AXIOM_CHECK(probe.meta.has_windows_times == meta.has_windows_times);
        AXIOM_CHECK(probe.meta.windows_creation_time == meta.windows_creation_time);
        AXIOM_CHECK(probe.meta.windows_access_time == meta.windows_access_time);
        AXIOM_CHECK(probe.meta.windows_write_time == meta.windows_write_time);
        AXIOM_CHECK(probe.meta.has_windows_security_descriptor ==
                    meta.has_windows_security_descriptor);
        AXIOM_CHECK(probe.meta.windows_security_descriptor ==
                    meta.windows_security_descriptor);
        AXIOM_CHECK(probe.meta.has_reparse_data == meta.has_reparse_data);
        AXIOM_CHECK(probe.meta.capture_warnings == meta.capture_warnings);

        std::error_code error;
        AXIOM_CHECK(probe.write_time == fs::last_write_time(file, error));
        AXIOM_CHECK(!error);
        AXIOM_CHECK(probe.size == fs::file_size(file, error));
        AXIOM_CHECK(!error);

        const auto identity = axiom::core::hardlink_identity(file);
        AXIOM_CHECK(probe.hardlink.has_value() == identity.has_value());
        if (probe.hardlink && identity) {
            AXIOM_CHECK(probe.hardlink->volume == identity->volume);
            AXIOM_CHECK(probe.hardlink->index_high == identity->index_high);
            AXIOM_CHECK(probe.hardlink->index_low == identity->index_low);
        }

        // Skipping capture_ads is allowed only where it would find nothing.
        if (!probe.named_streams) {
            AXIOM_CHECK(axiom::core::capture_ads(file).empty());
        }
        // Skipping capture_sparse_file likewise.
        if (!probe.sparse) {
            const auto captured = axiom::core::capture_sparse_file(file, probe.size);
            AXIOM_CHECK(!captured.map && captured.warning.empty());
        }
    }
    AXIOM_CHECK(axiom::core::probe_source_file(streamed).named_streams);
    AXIOM_CHECK(!axiom::core::probe_source_file(plain).named_streams);
    if (sparse_made) AXIOM_CHECK(axiom::core::probe_source_file(sparse).sparse);
    if (hardlinked) {
        AXIOM_CHECK(axiom::core::probe_source_file(link).hardlink.has_value());
    }

    // Not a regular file: the probe declines and the caller asks by path.
    AXIOM_CHECK(!axiom::core::probe_source_file(root).opened);
    AXIOM_CHECK(!axiom::core::probe_source_file(root / "missing.txt").opened);

    SetFileAttributesW(readonly.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::error_code error;
    fs::remove_all(root, error);
}
#endif

// The source walk reads kinds and sizes from the directory listing instead of
// asking per path; it must still visit what recursive_directory_iterator with
// per-path checks visited, in the same order, and descend into nothing that

// The Find query language: the instant filter's terms, compiled once.
void test_file_search_query() {
    using axiom::search::Entry;
    using axiom::search::EntryKind;
    using axiom::search::Query;
    using axiom::search::QueryOptions;

    axiom::search::Batch batch;
    axiom::search::Folder reports;
    reports.display = L"C:\\Work\\Reports";
    reports.filesystem = "C:\\Work\\Reports";
    batch.folders.push_back(reports);
    const auto add = [&](std::wstring name, EntryKind kind, std::uint64_t size, std::int64_t modified) {
        Entry entry;
        entry.name = std::move(name);
        entry.kind = kind;
        entry.size = size;
        entry.modified = modified;
        batch.entries.push_back(std::move(entry));
    };
    // 2026-03-15 12:00 UTC sits on 2026-03-15 in every time zone from -11 to +11.
    constexpr std::int64_t kMarch15 = 1773576000;
    add(L"Annual Report.docx", EntryKind::file, 2u << 20, kMarch15);
    add(L"notes.txt", EntryKind::file, 512, kMarch15 - 40 * 86400);
    add(L"Drafts", EntryKind::folder, 0, kMarch15);
    add(L"backup.zip", EntryKind::archive, 30u << 20, kMarch15);
    axiom::search::Index index;
    index.append(std::move(batch));

    const auto matching = [&](std::wstring_view text, QueryOptions options = {}) {
        std::wstring error;
        const auto query = Query::compile(text, options, &error);
        AXIOM_CHECK(query.has_value());
        std::vector<std::wstring> names;
        if (!query) return names;
        for (const auto& entry : index.entries()) {
            if (query->matches(index, entry)) names.push_back(entry.name);
        }
        return names;
    };
    using Names = std::vector<std::wstring>;
    AXIOM_CHECK(matching(L"").size() == 4);
    AXIOM_CHECK(matching(L"REPORT") == Names{L"Annual Report.docx"});
    AXIOM_CHECK(matching(L"annual docx") == Names{L"Annual Report.docx"});
    AXIOM_CHECK(matching(L"\"annual report\"") == Names{L"Annual Report.docx"});
    AXIOM_CHECK(matching(L"\"report annual\"").empty());
    AXIOM_CHECK(matching(L"-report").size() == 3);
    AXIOM_CHECK(matching(L"*.txt") == Names{L"notes.txt"});
    AXIOM_CHECK(matching(L"n?tes*") == Names{L"notes.txt"});
    AXIOM_CHECK(matching(L"ext:zip") == Names{L"backup.zip"});
    AXIOM_CHECK(matching(L"ext:.DOCX") == Names{L"Annual Report.docx"});
    AXIOM_CHECK(matching(L"size:>1M") == (Names{L"Annual Report.docx", L"backup.zip"}));
    AXIOM_CHECK(matching(L"size:<=512") == Names{L"notes.txt"});
    AXIOM_CHECK(matching(L"type:folder") == Names{L"Drafts"});
    AXIOM_CHECK(matching(L"kind:archive") == Names{L"backup.zip"});
    AXIOM_CHECK(matching(L"date:2026-03-15").size() == 3);
    AXIOM_CHECK(matching(L"date:<2026-03-01") == Names{L"notes.txt"});
    // '?' stands for the separator, which differs between platforms.
    AXIOM_CHECK(matching(L"path:*reports?notes*") == Names{L"notes.txt"});
    AXIOM_CHECK(matching(L"work").empty());

    QueryOptions match_case;
    match_case.match_case = true;
    AXIOM_CHECK(matching(L"report", match_case).empty());
    AXIOM_CHECK(matching(L"Report", match_case) == Names{L"Annual Report.docx"});
    QueryOptions whole;
    whole.whole_name = true;
    AXIOM_CHECK(matching(L"notes", whole).empty());
    AXIOM_CHECK(matching(L"NOTES.TXT", whole) == Names{L"notes.txt"});
    QueryOptions with_path;
    with_path.search_path = true;
    AXIOM_CHECK(matching(L"work", with_path).size() == 4);
    QueryOptions folders_only;
    folders_only.files = false;
    folders_only.archives = false;
    AXIOM_CHECK(matching(L"", folders_only) == Names{L"Drafts"});

    std::wstring error;
    AXIOM_CHECK(!Query::compile(L"size:huge", {}, &error) && !error.empty());
    AXIOM_CHECK(axiom::search::parse_size_text(L"64 MB") == (64ull << 20));
    AXIOM_CHECK(axiom::search::parse_size_text(L"1.5g") == (3ull << 29));
    AXIOM_CHECK(axiom::search::parse_size_text(L"512") == 512u);
    AXIOM_CHECK(!axiom::search::parse_size_text(L"lots"));
    AXIOM_CHECK(!Query::compile(L"date:yesterday", {}, &error));
    AXIOM_CHECK(!Query::compile(L"type:spreadsheet", {}, &error));

    AXIOM_CHECK(axiom::search::looks_like_archive_name("a.axar"));
    AXIOM_CHECK(axiom::search::looks_like_archive_name("A.TAR.GZ"));
    AXIOM_CHECK(axiom::search::looks_like_archive_name("set.r07"));
    AXIOM_CHECK(!axiom::search::looks_like_archive_name("photo.gz.jpg"));
    AXIOM_CHECK(axiom::search::matches_archive_patterns(L"", "x.zip"));
    AXIOM_CHECK(axiom::search::matches_archive_patterns(L"*.7z; *.ZIP", "x.zip"));
    AXIOM_CHECK(!axiom::search::matches_archive_patterns(L"*.7z;*.rar", "x.zip"));
}

// The Find walk: everything beneath the roots, folders on several threads,
// archives opened once, links listed but never followed.
void test_file_search_walk() {
    const auto root = make_temp_dir();
    const auto tree = root / "tree";
    fs::create_directories(tree / "a" / "b");
    fs::create_directories(tree / "empty");
    write_all(tree / "top.txt", bytes_from_string("top"));
    write_all(tree / "a" / "one.bin", std::vector<std::uint8_t>(777, 1));
    write_all(tree / "a" / "b" / "deep.txt", bytes_from_string("deep"));
    const fs::path hidden_name =
#if defined(_WIN32)
        "secret.txt";
#else
        ".secret";
#endif
    write_all(tree / hidden_name, bytes_from_string("hidden"));
#if defined(_WIN32)
    SetFileAttributesW((tree / hidden_name).c_str(), FILE_ATTRIBUTE_HIDDEN);
#endif

    const auto packed = root / "packed";
    fs::create_directories(packed / "inner" / "sub");
    write_all(packed / "inner" / "sub" / "needle.txt", bytes_from_string("found inside"));
    axiom::create_archive({packed / "inner"}, tree / "a" / "plain.axar");
    axiom::CompressionOptions locked;
    locked.password = "walk-secret";
    locked.encrypt_header = true;
    axiom::create_archive({packed / "inner"}, tree / "locked.axar", locked);

    const auto outside = root / "outside";
    fs::create_directories(outside);
    write_all(outside / "never.txt", bytes_from_string("not beneath the tree"));
#if defined(_WIN32)
    const std::string link_command = "cmd /c mklink /J \"" + (tree / "jump").string() + "\" \"" +
                                     outside.string() + "\" >nul 2>&1";
    const bool linked = std::system(link_command.c_str()) == 0;
#else
    std::error_code link_error;
    fs::create_directory_symlink(outside, tree / "jump", link_error);
    const bool linked = !link_error;
#endif

    const auto run = [&](axiom::search::WalkOptions options) {
        axiom::search::Index index;
        std::mutex lock;
        axiom::search::walk({tree}, options, {}, [&](axiom::search::Batch&& batch) {
            std::lock_guard guard(lock);
            index.append(std::move(batch));
        });
        std::set<std::wstring> paths;
        for (const auto& entry : index.entries()) paths.insert(index.display_path(entry));
        return std::make_pair(std::move(index), std::move(paths));
    };
    const auto display = [](const fs::path& path) {
        return std::wstring(path.wstring());
    };

    axiom::search::WalkOptions everything;
    everything.search_archives = true;
    for (unsigned threads : {1u, 4u}) {
        everything.threads = threads;
        const auto [index, paths] = run(everything);
        AXIOM_CHECK(paths.contains(display(tree / "top.txt")));
        AXIOM_CHECK(paths.contains(display(tree / "a" / "b" / "deep.txt")));
        AXIOM_CHECK(paths.contains(display(tree / "empty")));
        AXIOM_CHECK(paths.contains(display(tree / hidden_name)));
        AXIOM_CHECK(!paths.contains(display(tree / "jump" / "never.txt")));
        if (linked) AXIOM_CHECK(paths.contains(display(tree / "jump")));
        // Inside the archive, with its implied folder.
        const std::wstring inside = display(tree / "a" / "plain.axar") + L" :: /inner/sub/needle.txt";
        AXIOM_CHECK(paths.contains(inside));
        AXIOM_CHECK(paths.contains(display(tree / "a" / "plain.axar") + L" :: /inner/sub"));
        // The encrypted archive is listed as a file but not opened.
        AXIOM_CHECK(paths.contains(display(tree / "locked.axar")));
        AXIOM_CHECK(index.skipped_encrypted() == 1);
        const std::size_t expected = (linked ? 1u : 0u) + 12u;
        AXIOM_CHECK(index.entries().size() == expected);
        for (const auto& entry : index.entries()) {
            if (entry.name == L"one.bin") AXIOM_CHECK(entry.size == 777 && entry.modified > 0);
            if (entry.name == L"plain.axar") {
                AXIOM_CHECK(entry.kind == axiom::search::EntryKind::archive);
            }
            if (entry.name == L"needle.txt") {
                AXIOM_CHECK(entry.archive_path == "inner/sub/needle.txt");
                const auto& folder = index.folder(entry.folder);
                AXIOM_CHECK(folder.archive != axiom::search::kNoArchive);
                AXIOM_CHECK(folder.archive_directory == "inner/sub");
                AXIOM_CHECK(index.archive(folder.archive) == tree / "a" / "plain.axar");
            }
        }
    }

    // One level, no hidden files, no archives.
    axiom::search::WalkOptions shallow;
    shallow.recurse = false;
    shallow.include_hidden = false;
    {
        const auto [index, paths] = run(shallow);
        AXIOM_CHECK(paths.contains(display(tree / "top.txt")));
        AXIOM_CHECK(paths.contains(display(tree / "a")));
        AXIOM_CHECK(!paths.contains(display(tree / "a" / "one.bin")));
        AXIOM_CHECK(!paths.contains(display(tree / hidden_name)));
        AXIOM_CHECK(index.skipped_encrypted() == 0);
    }

    // Archive types restrict which archives are opened.
    axiom::search::WalkOptions only_zip = everything;
    only_zip.archive_patterns = L"*.zip";
    AXIOM_CHECK(!run(only_zip).second.contains(
        display(tree / "a" / "plain.axar") + L" :: /inner/sub/needle.txt"));

    // Excluded folders are left out with their contents, on disk by name or
    // path and inside archives.
    {
        axiom::search::WalkOptions excluding = everything;
        excluding.threads = 0;
        excluding.exclude_folders = L"B; sub";
        const auto [index, paths] = run(excluding);
        AXIOM_CHECK(!paths.contains(display(tree / "a" / "b")));
        AXIOM_CHECK(!paths.contains(display(tree / "a" / "b" / "deep.txt")));
        AXIOM_CHECK(paths.contains(display(tree / "a" / "one.bin")));
        AXIOM_CHECK(paths.contains(display(tree / "a" / "plain.axar") + L" :: /inner"));
        AXIOM_CHECK(!paths.contains(display(tree / "a" / "plain.axar") + L" :: /inner/sub"));
        AXIOM_CHECK(!paths.contains(
            display(tree / "a" / "plain.axar") + L" :: /inner/sub/needle.txt"));
        excluding.exclude_folders = L"*/a/b";
        const auto by_path = run(excluding).second;
        AXIOM_CHECK(!by_path.contains(display(tree / "a" / "b" / "deep.txt")));
        AXIOM_CHECK(by_path.contains(display(tree / "a" / "one.bin")));
        AXIOM_CHECK(by_path.contains(display(tree / "empty")));
    }

    // A stopped walk returns promptly with what it has.
    std::stop_source stopped;
    stopped.request_stop();
    std::size_t delivered = 0;
    axiom::search::walk({tree}, everything, stopped.get_token(),
                        [&](axiom::search::Batch&& batch) { delivered += batch.entries.size(); });
    AXIOM_CHECK(delivered == 0);

    std::error_code cleanup;
#if defined(_WIN32)
    SetFileAttributesW((tree / hidden_name).c_str(), FILE_ATTRIBUTE_NORMAL);
#endif
    fs::remove(tree / "jump", cleanup);
    fs::remove_all(root, cleanup);
}

// Find results: name order, folder excludes, archive details, and sorting.
void test_file_search_sort_exclude() {
    using axiom::search::compare_names;
    AXIOM_CHECK(compare_names(L"file2", L"file10") < 0);
    AXIOM_CHECK(compare_names(L"file10", L"file2") > 0);
    AXIOM_CHECK(compare_names(L"File2", L"file2") == 0);
    AXIOM_CHECK(compare_names(L"img007", L"img7") == 0);
    AXIOM_CHECK(compare_names(L"abc", L"abcd") < 0);
    AXIOM_CHECK(compare_names(L"a9z", L"a10a") < 0);
    AXIOM_CHECK(compare_names(L"beta", L"Alpha") > 0);

    const axiom::search::FolderExcludes none(L" ; ");
    AXIOM_CHECK(none.empty());
    const axiom::search::FolderExcludes excludes(L"node_modules; .git ;build\\;C:\\Temp\\*");
    AXIOM_CHECK(!excludes.empty());
    AXIOM_CHECK(excludes.excludes(L"Node_Modules", L""));
    AXIOM_CHECK(excludes.excludes(L".git", L"D:\\work\\.git"));
    AXIOM_CHECK(excludes.excludes(L"build", L""));
    AXIOM_CHECK(!excludes.excludes(L"builds", L""));
    AXIOM_CHECK(excludes.excludes(L"x", L"c:\\temp\\x"));
    AXIOM_CHECK(excludes.excludes(L"x", L"C:/Temp/x/"));
    AXIOM_CHECK(!excludes.excludes(L"x", L"D:\\Temp\\x"));

    // Inside an archive: what it records about each entry is kept, and an
    // excluded folder goes with everything beneath it, wherever it is.
    std::vector<axiom::ArchiveEntry> listed(4);
    listed[0].path = "src/main.cpp";
    listed[0].size = 100;
    listed[0].packed_size = 40;
    listed[0].crc32 = 0xABCD1234u;
    listed[0].has_crc32 = true;
    listed[1].path = "node_modules/pkg/index.js";
    listed[2].path = "a/node_modules/x.js";
    listed[3].path = "docs";
    listed[3].is_directory = true;
    axiom::search::Batch archived;
    axiom::search::add_archive_entries(archived, "pack.zip", listed, {}, true, &excludes);
    std::set<std::string> inside;
    for (const auto& entry : archived.entries) {
        inside.insert(entry.archive_path);
        if (entry.archive_path == "src/main.cpp") {
            AXIOM_CHECK(entry.has_packed && entry.packed == 40);
            AXIOM_CHECK(entry.has_crc32 && entry.crc32 == 0xABCD1234u);
            AXIOM_CHECK(entry.size == 100);
        }
        if (entry.archive_path == "src") AXIOM_CHECK(!entry.has_packed && !entry.has_crc32);
    }
    AXIOM_CHECK((inside == std::set<std::string>{"src", "src/main.cpp", "a", "docs"}));

    // Sorting.
    axiom::search::Batch batch;
    batch.folders.resize(2);
    batch.folders[0].display = L"C:\\one";
    batch.folders[1].display = L"C:\\Two";
    const auto add = [&](const wchar_t* name, std::uint32_t folder, axiom::search::EntryKind kind,
                         std::uint64_t size, std::int64_t modified) {
        axiom::search::Entry entry;
        entry.name = name;
        entry.folder = folder;
        entry.kind = kind;
        entry.size = size;
        entry.modified = modified;
        batch.entries.push_back(std::move(entry));
    };
    using Kind = axiom::search::EntryKind;
    add(L"file10", 0, Kind::file, 5, 300);     // 0
    add(L"file2", 1, Kind::file, 50, 100);     // 1
    add(L"alpha", 1, Kind::folder, 0, 200);    // 2
    add(L"beta.zip", 0, Kind::archive, 20, 0); // 3
    batch.entries[3].has_packed = true;
    batch.entries[3].packed = 7;
    axiom::search::Index index;
    index.append(std::move(batch));
    using Key = axiom::search::SortKey;
    const auto sorted = [&](Key key, bool ascending) {
        std::vector<std::uint32_t> matches{0, 1, 2, 3};
        axiom::search::sort_matches(index, matches, key, ascending);
        return matches;
    };
    using Order = std::vector<std::uint32_t>;
    AXIOM_CHECK((sorted(Key::name, true) == Order{2, 3, 1, 0}));
    AXIOM_CHECK((sorted(Key::name, false) == Order{0, 1, 3, 2}));
    AXIOM_CHECK((sorted(Key::size, true) == Order{0, 3, 1, 2}));
    AXIOM_CHECK((sorted(Key::type, true) == Order{2, 1, 0, 3}));
    AXIOM_CHECK((sorted(Key::location, true) == Order{3, 0, 2, 1}));
    AXIOM_CHECK((sorted(Key::modified, true) == Order{1, 2, 0, 3}));
    AXIOM_CHECK((sorted(Key::packed, true) == Order{3, 2, 1, 0}));
    // Matches that arrive later merge into the order already shown.
    for (const Key key : {Key::name, Key::size, Key::location}) {
        for (const bool ascending : {true, false}) {
            std::vector<std::uint32_t> matches{3, 0};
            axiom::search::sort_matches(index, matches, key, ascending);
            matches.push_back(2);
            matches.push_back(1);
            axiom::search::merge_matches(index, matches, 2, key, ascending);
            AXIOM_CHECK(matches == sorted(key, ascending));
        }
    }
}

// Content search: the text as UTF-8 or UTF-16LE, across read boundaries.
void test_file_search_content_pattern() {
    using axiom::search::ContentPattern;
    using axiom::search::ContentScan;
    const auto bytes_of = [](std::string_view text) {
        return std::vector<std::uint8_t>(text.begin(), text.end());
    };
    const auto utf16 = [](std::u16string_view text, bool odd) {
        std::vector<std::uint8_t> out;
        if (odd) out.push_back('x');
        for (const char16_t unit : text) {
            out.push_back(static_cast<std::uint8_t>(unit & 0xFF));
            out.push_back(static_cast<std::uint8_t>(unit >> 8));
        }
        return out;
    };
    const auto finds = [](const ContentPattern& pattern, const std::vector<std::uint8_t>& data,
                          std::size_t piece) {
        ContentScan scan(pattern);
        for (std::size_t at = 0; at < data.size(); at += piece) {
            const std::size_t size = std::min(piece, data.size() - at);
            if (scan.feed({data.data() + at, size})) break;
        }
        return scan.found();
    };
    const auto folded = ContentPattern::compile(L"Needle", false);
    const auto exact = ContentPattern::compile(L"Needle", true);
    AXIOM_CHECK(folded && exact);
    const auto text = bytes_of("a haystack with a NEEDLE in it");
    for (const std::size_t piece : {std::size_t{1}, std::size_t{3}, std::size_t{4096}}) {
        AXIOM_CHECK(finds(*folded, text, piece));
        AXIOM_CHECK(!finds(*exact, text, piece));
        AXIOM_CHECK(finds(*exact, bytes_of("...Needle..."), piece));
        AXIOM_CHECK(finds(*folded, utf16(u"UTF-16 text: needle here", false), piece));
        AXIOM_CHECK(finds(*folded, utf16(u"UTF-16 text: needle here", true), piece));
        AXIOM_CHECK(!finds(*folded, bytes_of("no match: needl e"), piece));
    }
    // Non-ASCII letters fold in UTF-16 (on Windows, from the invariant locale)
    // and must be written as is in UTF-8. Escapes keep the source ASCII.
    const auto umlaut = ContentPattern::compile(L"\u00c4rger", false);
    AXIOM_CHECK(umlaut);
#if defined(_WIN32)
    AXIOM_CHECK(finds(*umlaut, utf16(u"kein \u00e4rger", false), 7));
#endif
    AXIOM_CHECK(finds(*umlaut, bytes_of("kein \xC3\x84rger"), 7));
    AXIOM_CHECK(!ContentPattern::compile(L"", false));
}

// redirects.
void test_source_tree_walk() {
    const auto root = make_temp_dir();
    const auto tree = root / "tree";
    fs::create_directories(tree / "a" / "b");
    fs::create_directories(tree / "empty");
    fs::create_directories(tree / "z");
    write_all(tree / "top.txt", bytes_from_string("top"));
    write_all(tree / "a" / "one.bin", std::vector<std::uint8_t>(1234, 7));
    write_all(tree / "a" / "b" / "deep.txt", bytes_from_string("deep file"));
    write_all(tree / "z" / "last.txt", bytes_from_string(""));
    const auto outside = root / "outside";
    fs::create_directories(outside);
    write_all(outside / "hidden.txt", bytes_from_string("must not be walked"));
    bool linked = false;
#if defined(_WIN32)
    const std::string command = "cmd /c mklink /J \"" + (tree / "junction").string() +
                                "\" \"" + outside.string() + "\" >nul 2>&1";
    linked = std::system(command.c_str()) == 0;
#else
    std::error_code link_error;
    fs::create_directory_symlink(outside, tree / "dirlink", link_error);
    linked = !link_error;
#endif

    using Kind = axiom::core::SourceEntryKind;
    std::vector<std::pair<fs::path, Kind>> walked;
    std::error_code error;
    AXIOM_CHECK(axiom::core::walk_source_tree(
        tree,
        [&](const axiom::core::SourceEntry& entry) {
            walked.emplace_back(entry.path, entry.kind);
            if (entry.kind == Kind::regular_file && entry.size) {
                AXIOM_CHECK(*entry.size == fs::file_size(entry.path));
            }
        },
        error));
    AXIOM_CHECK(!error);

    // The classification the scanners made before, one path query at a time.
    std::vector<std::pair<fs::path, Kind>> expected;
    std::error_code iteration_error;
    for (fs::recursive_directory_iterator it(
             tree, fs::directory_options::skip_permission_denied, iteration_error),
         end;
         it != end && !iteration_error; it.increment(iteration_error)) {
        std::error_code status_error;
        const auto status = fs::symlink_status(it->path(), status_error);
        if (status_error) continue;
        if (fs::is_symlink(status)) {
            expected.emplace_back(it->path(), Kind::symlink);
        } else if (axiom::core::is_reparse_point(it->path())) {
            expected.emplace_back(it->path(), Kind::reparse_point);
            it.disable_recursion_pending();
        } else if (fs::is_directory(status)) {
            expected.emplace_back(it->path(), Kind::directory);
        } else if (fs::is_regular_file(status)) {
            expected.emplace_back(it->path(), Kind::regular_file);
        }
    }
    AXIOM_CHECK(walked == expected);
    AXIOM_CHECK(walked.size() == (linked ? 9u : 8u));
    for (const auto& [path, kind] : walked) {
        AXIOM_CHECK(path.filename() != "hidden.txt");
    }

    // A missing root fails the walk; an empty folder visits nothing.
    walked.clear();
    AXIOM_CHECK(!axiom::core::walk_source_tree(
        root / "missing", [&](const axiom::core::SourceEntry&) {}, error));
    AXIOM_CHECK(static_cast<bool>(error));
    AXIOM_CHECK(axiom::core::walk_source_tree(
        tree / "empty",
        [&](const axiom::core::SourceEntry& entry) { walked.emplace_back(entry.path, entry.kind); },
        error));
    AXIOM_CHECK(walked.empty());

    std::error_code cleanup;
#if defined(_WIN32)
    fs::remove(tree / "junction", cleanup);
#else
    fs::remove(tree / "dirlink", cleanup);
#endif
    fs::remove_all(root, cleanup);
}

#if defined(_WIN32)
// Resolve System32's bsdtar explicitly. A bare "tar" picks up whichever tar is
// first on PATH, and the MSYS/Git build reads a "C:\..." argument as a remote
// host spec ("Cannot connect to C") and fails. The library resolves tar the
// same way, so this also matches what the provider under test actually runs.
std::string windows_tar_command() {
    wchar_t system_dir[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system_dir, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return "tar";
    }
    const fs::path candidate = fs::path(system_dir) / L"tar.exe";
    std::error_code ec;
    if (!fs::exists(candidate, ec)) {
        return "tar";
    }
    return "\"" + candidate.string() + "\"";
}

// std::system runs the string through `cmd /c`, which strips the outer quote
// pair when the command begins with a quote -- splitting a quoted program path
// mid-way. Wrapping the whole command in one more quote pair is the documented
// way to keep it intact.
int run_shell_command(const std::string& command) {
    return std::system(("\"" + command + "\"").c_str());
}

bool windows_tar_available() {
    return run_shell_command(windows_tar_command() + " --version >nul 2>nul") == 0;
}

std::string quote_for_command(const fs::path& path) {
    std::string text = path.string();
    std::string quoted = "\"";
    for (char ch : text) {
        if (ch == '"') quoted += "\\\"";
        else quoted.push_back(ch);
    }
    quoted.push_back('"');
    return quoted;
}

std::optional<fs::path> bundled_7z_for_tests() {
    std::vector<fs::path> roots;
    roots.push_back(fs::current_path());
    roots.push_back(fs::current_path().parent_path());
    roots.push_back(fs::current_path() / "out" / "Release");
    roots.push_back(fs::current_path() / "out" / "Debug");
    for (const auto& root : roots) {
        const fs::path bundled = root / "third_party" / "7zip" / "win-x64" / "7z.exe";
        std::error_code ec;
        if (fs::exists(bundled, ec)) return bundled;
        const fs::path staged = root / "backends" / "7zip" / "7z.exe";
        if (fs::exists(staged, ec)) return staged;
    }
    return std::nullopt;
}

// A 7z whose paths run past 260 characters once extracted, as a Python
// install inside one does. Axiom used to stage it in the temp folder, whose
// prefix pushed such entries past the limit and failed the whole extraction.
void test_seven_zip_long_paths() {
    const auto seven_zip = bundled_7z_for_tests();
    if (!seven_zip) return;
    DWORD long_paths = 0;
    DWORD size = sizeof(long_paths);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\FileSystem",
                 L"LongPathsEnabled", RRF_RT_REG_DWORD, nullptr, &long_paths, &size);

    const auto root = make_temp_dir();
    // Each level 40 characters: six levels and the name pass 260 with the root.
    fs::path relative = "src";
    for (int level = 0; level < 6; ++level) {
        relative /= std::string(36, static_cast<char>('a' + level)) + "_dir";
    }
    const fs::path inner = relative / "deep_file_with_a_long_name.txt";
    const fs::path shallow = fs::path("src") / "top.txt";
    if (long_paths == 1) {
        fs::create_directories(root / relative);
        write_all(root / inner, bytes_from_string("deep contents"));
    }
    fs::create_directories(root / "src");
    write_all(root / shallow, bytes_from_string("top contents"));
    const fs::path archive = root / "long.7z";
    const std::string command = "cd /d " + quote_for_command(root) + " && " +
                                quote_for_command(*seven_zip) + " a -t7z -mx=1 " +
                                quote_for_command(archive) + " src >nul 2>nul";
    if (std::system(command.c_str()) != 0) return;
    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);

    const auto no_staging_left = [](const fs::path& folder) {
        std::error_code ec;
        for (const auto& item : fs::directory_iterator(folder, ec)) {
            if (item.path().filename().wstring().starts_with(L".axiom-")) return false;
        }
        return true;
    };
    const fs::path everything = root / "all";
    axiom::ExtractOptions options;
    provider->extract_all(archive, everything, options);
    AXIOM_CHECK(read_all(everything / shallow) == bytes_from_string("top contents"));
    AXIOM_CHECK(no_staging_left(everything));
    if (long_paths == 1) {
        AXIOM_CHECK((everything / inner).native().size() > 260);
        AXIOM_CHECK(read_all(everything / inner) == bytes_from_string("deep contents"));

        // A selection, as a drag out of the window extracts.
        const fs::path selected = root / "selected";
        provider->extract_selected(archive, {"src/" + std::string(36, 'a') + "_dir"}, selected,
                                   options);
        AXIOM_CHECK(read_all(selected / inner) == bytes_from_string("deep contents"));
        AXIOM_CHECK(!fs::exists(selected / shallow));
        AXIOM_CHECK(no_staging_left(selected));
    }
    std::error_code cleanup;
    fs::remove_all(root, cleanup);
}

void test_unicode_path_archive_probe() {
    const auto root = make_temp_dir();
    const auto unicode_file = root / L"\u0dc3\u0dd2\u0d82\u0dc4\u0dbd-not-archive.txt";
    write_all(unicode_file, bytes_from_string("not an archive"));

    bool threw = false;
    try {
        AXIOM_CHECK(!axiom::is_supported_archive(unicode_file));
        AXIOM_CHECK(axiom::archive_provider_for_path(unicode_file) == nullptr);
    } catch (...) {
        threw = true;
    }
    AXIOM_CHECK(!threw);

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_unicode_archive_entry_names() {
    const auto root = make_temp_dir();
    const auto source = root / L"source";
    const auto unicode_directory = source / L"\u0dc3\u0dd2\u0d82\u0dc4\u0dbd";
    const auto unicode_file = unicode_directory / L"\u6587\u4ef6-\U0001f680.txt";
    fs::create_directories(unicode_directory);
    write_all(unicode_file, bytes_from_string("unicode archive entry"));

    const std::string expected = utf8_bytes(
        u8"source/\u0dc3\u0dd2\u0d82\u0dc4\u0dbd/\u6587\u4ef6-\U0001f680.txt");
    const auto contains_expected = [&expected](const std::vector<axiom::ArchiveEntry>& entries) {
        return std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
            return entry.path == expected;
        });
    };

    const auto axar = root / "unicode.axar";
    axiom::create_archive({source}, axar, {});
    AXIOM_CHECK(contains_expected(axiom::list_archive(axar)));
    const auto axar_output = root / "axar-output";
    axiom::extract_archive(axar, axar_output, {});
    AXIOM_CHECK(read_all(axar_output / L"source" / L"\u0dc3\u0dd2\u0d82\u0dc4\u0dbd" /
                         L"\u6587\u4ef6-\U0001f680.txt") ==
                bytes_from_string("unicode archive entry"));

    const auto zip = root / "unicode.zip";
    const auto* zip_provider = axiom::archive_provider_for_path(zip);
    AXIOM_CHECK(zip_provider != nullptr);
    AXIOM_CHECK(zip_provider->info().format == axiom::ArchiveFormat::zip);
    zip_provider->create({source}, zip, {});
    AXIOM_CHECK(contains_expected(zip_provider->list(zip)));
    const auto zip_output = root / "zip-output";
    zip_provider->extract_all(zip, zip_output, {});
    AXIOM_CHECK(read_all(zip_output / L"source" / L"\u0dc3\u0dd2\u0d82\u0dc4\u0dbd" /
                         L"\u6587\u4ef6-\U0001f680.txt") ==
                bytes_from_string("unicode archive entry"));

    // Single-file compression also reports progress using UTF-8 path text.
    const auto single_archive = root / L"\u6587\u4ef6-\U0001f680.axc";
    axiom::CompressionOptions options;
    options.operation = std::make_shared<axiom::OperationControl>();
    axiom::compress_file(unicode_file, single_archive, options);
    AXIOM_CHECK(fs::exists(single_archive));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_write_be16(std::vector<std::uint8_t>& bytes, std::size_t offset,
                     std::uint16_t value) {
    AXIOM_CHECK(offset + 2 <= bytes.size());
    bytes[offset] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

void test_write_be32(std::vector<std::uint8_t>& bytes, std::size_t offset,
                     std::uint32_t value) {
    AXIOM_CHECK(offset + 4 <= bytes.size());
    bytes[offset] = static_cast<std::uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 16);
    bytes[offset + 2] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 3] = static_cast<std::uint8_t>(value);
}

std::vector<std::uint8_t> make_iso_directory_record(std::string name,
                                                    std::uint32_t extent,
                                                    std::uint32_t size,
                                                    bool directory) {
    std::size_t record_size = 33 + name.size();
    if ((record_size & 1u) != 0) ++record_size;
    std::vector<std::uint8_t> record(record_size);
    record[0] = static_cast<std::uint8_t>(record_size);
    test_write_le32(record, 2, extent);
    test_write_be32(record, 6, extent);
    test_write_le32(record, 10, size);
    test_write_be32(record, 14, size);
    record[18] = 126;  // 2026
    record[19] = 7;
    record[20] = 5;
    record[21] = 10;
    record[22] = 30;
    record[23] = 0;
    record[24] = 0;
    record[25] = directory ? 0x02 : 0x00;
    test_write_le16(record, 28, 1);
    test_write_be16(record, 30, 1);
    record[32] = static_cast<std::uint8_t>(name.size());
    std::copy(name.begin(), name.end(), record.begin() + 33);
    return record;
}

void put_iso_record(std::vector<std::uint8_t>& image,
                    std::size_t sector,
                    std::size_t& cursor,
                    const std::vector<std::uint8_t>& record) {
    constexpr std::size_t kSectorSize = 2048;
    const std::size_t offset = sector * kSectorSize + cursor;
    AXIOM_CHECK(offset + record.size() <= image.size());
    std::copy(record.begin(), record.end(), image.begin() + static_cast<std::ptrdiff_t>(offset));
    cursor += record.size();
}

void test_iso_native_listing_provider_layer() {
    constexpr std::size_t kSectorSize = 2048;
    constexpr std::uint32_t kRootSector = 18;
    constexpr std::uint32_t kFolderSector = 19;
    constexpr std::uint32_t kHelloSector = 20;
    constexpr std::uint32_t kNestedSector = 21;

    std::vector<std::uint8_t> image(22 * kSectorSize);
    const auto root_record =
        make_iso_directory_record(std::string(1, '\0'), kRootSector,
                                  static_cast<std::uint32_t>(kSectorSize), true);

    const std::size_t primary_offset = 16 * kSectorSize;
    image[primary_offset] = 1;
    std::memcpy(image.data() + primary_offset + 1, "CD001", 5);
    image[primary_offset + 6] = 1;
    std::copy(root_record.begin(), root_record.end(),
              image.begin() + static_cast<std::ptrdiff_t>(primary_offset + 156));

    const std::size_t terminator_offset = 17 * kSectorSize;
    image[terminator_offset] = 255;
    std::memcpy(image.data() + terminator_offset + 1, "CD001", 5);
    image[terminator_offset + 6] = 1;

    std::size_t cursor = 0;
    put_iso_record(image, kRootSector, cursor, root_record);
    put_iso_record(image, kRootSector, cursor,
                   make_iso_directory_record(std::string(1, '\1'), kRootSector,
                                             static_cast<std::uint32_t>(kSectorSize), true));
    put_iso_record(image, kRootSector, cursor,
                   make_iso_directory_record("HELLO.TXT;1", kHelloSector, 5, false));
    put_iso_record(image, kRootSector, cursor,
                   make_iso_directory_record("FOLDER", kFolderSector,
                                             static_cast<std::uint32_t>(kSectorSize), true));

    cursor = 0;
    put_iso_record(image, kFolderSector, cursor,
                   make_iso_directory_record(std::string(1, '\0'), kFolderSector,
                                             static_cast<std::uint32_t>(kSectorSize), true));
    put_iso_record(image, kFolderSector, cursor,
                   make_iso_directory_record(std::string(1, '\1'), kRootSector,
                                             static_cast<std::uint32_t>(kSectorSize), true));
    put_iso_record(image, kFolderSector, cursor,
                   make_iso_directory_record("NESTED.BIN;1", kNestedSector, 4, false));
    std::memcpy(image.data() + kHelloSector * kSectorSize, "hello", 5);
    std::memcpy(image.data() + kNestedSector * kSectorSize, "data", 4);

    const auto root = make_temp_dir();
    const auto archive = root / "disc-image.without_iso_extension";
    write_all(archive, image);

    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    AXIOM_CHECK(provider->info().format == axiom::ArchiveFormat::iso);

    const auto capabilities = provider->capabilities(archive);
    AXIOM_CHECK(capabilities.list);
    AXIOM_CHECK(capabilities.packed_sizes);

    const auto entries = provider->list(archive);
    AXIOM_CHECK(entries.size() == 3);
    const auto hello = std::find_if(entries.begin(), entries.end(),
        [](const axiom::ArchiveEntry& entry) {
            return entry.path == "HELLO.TXT" && !entry.is_directory;
        });
    AXIOM_CHECK(hello != entries.end());
    AXIOM_CHECK(hello->size == 5);
    AXIOM_CHECK(hello->packed_size.has_value() && *hello->packed_size == 5);
    AXIOM_CHECK(!hello->has_crc32);
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(),
        [](const axiom::ArchiveEntry& entry) {
            return entry.path == "FOLDER" && entry.is_directory;
        }));
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(),
        [](const axiom::ArchiveEntry& entry) {
            return entry.path == "FOLDER/NESTED.BIN" && !entry.is_directory &&
                   entry.size == 4;
        }));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_system_archive_provider_layer() {
    if (!windows_tar_available()) {
        return;
    }

    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source / "folder");
    write_all(source / "folder" / "hello.txt",
              bytes_from_string("system archive provider payload"));
    write_all(source / "top.txt", bytes_from_string("top-level payload"));

    const auto archive = root / "sample.not_tar";
    const std::string command =
        windows_tar_command() + " -cf \"" + archive.string() + "\" -C \"" + source.string() +
        "\" folder top.txt";
    AXIOM_CHECK(run_shell_command(command) == 0);

    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    AXIOM_CHECK(provider->info().format == axiom::ArchiveFormat::tar);
    AXIOM_CHECK(!provider->info().native);

    const auto capabilities = provider->capabilities(archive);
    AXIOM_CHECK(capabilities.list);
    AXIOM_CHECK(capabilities.extract);
    AXIOM_CHECK(capabilities.test);
    AXIOM_CHECK(capabilities.selective_extract);
    AXIOM_CHECK(!capabilities.create);
    AXIOM_CHECK(!capabilities.update);
    AXIOM_CHECK(!capabilities.delete_entries);
    AXIOM_CHECK(!capabilities.move_entries);

    const auto entries = provider->list(archive);
    AXIOM_CHECK(std::any_of(entries.begin(), entries.end(), [](const axiom::ArchiveEntry& entry) {
        return entry.path == "folder/hello.txt" && !entry.is_directory &&
               entry.size == std::strlen("system archive provider payload");
    }));

    provider->test(archive);

    const auto selected = root / "selected";
    provider->extract_selected(archive, {"folder/hello.txt"}, selected, {});
    AXIOM_CHECK(read_all(selected / "folder" / "hello.txt") ==
                bytes_from_string("system archive provider payload"));
    AXIOM_CHECK(!fs::exists(selected / "top.txt"));

    const auto full = root / "full";
    provider->extract_all(archive, full, {});
    AXIOM_CHECK(read_all(full / "folder" / "hello.txt") ==
                bytes_from_string("system archive provider payload"));
    AXIOM_CHECK(read_all(full / "top.txt") == bytes_from_string("top-level payload"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Files extracted from a downloaded archive carry its Mark of the Web, so
// SmartScreen and Protected View still see where they came from.
void test_mark_of_the_web() {
    const auto root = make_temp_dir();
    const auto source = root / "src";
    fs::create_directories(source);
    write_all(source / "notes.txt", bytes_from_string("plain text"));
    write_all(source / "tool.exe", bytes_from_string("MZ not really a program"));
    write_all(source / "claims-local.txt", bytes_from_string("stored mark"));

    const auto write_stream = [](const fs::path& file, const std::string& stream,
                                 const std::string& data) {
        const std::wstring path = file.wstring() + L":" + std::wstring(stream.begin(), stream.end());
        const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
        DWORD wrote = 0;
        WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr);
        CloseHandle(handle);
    };
    const auto read_stream = [](const fs::path& file) -> std::optional<std::string> {
        const std::wstring path = file.wstring() + L":Zone.Identifier";
        const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
        std::string data(4096, '\0');
        DWORD got = 0;
        ReadFile(handle, data.data(), static_cast<DWORD>(data.size()), &got, nullptr);
        CloseHandle(handle);
        data.resize(got);
        return data;
    };
    const auto write_time = [](const fs::path& file) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data);
        return (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
               data.ftLastWriteTime.dwLowDateTime;
    };

    // A file that arrived with a stored mark claiming a local origin, and a
    // second named stream, which sends extraction down the by-name path.
    write_stream(source / "claims-local.txt", "Zone.Identifier", "[ZoneTransfer]\r\nZoneId=0\r\n");
    write_stream(source / "claims-local.txt", "note", "other stream");

    const std::string downloaded =
        "[ZoneTransfer]\r\nZoneId=3\r\nReferrerUrl=https://example.test/\r\n"
        "HostUrl=https://example.test/files/a.zip\r\nLastWriterPackageFamilyName=x\r\n";
    const std::string expected_mark =
        "[ZoneTransfer]\r\nZoneId=3\r\nReferrerUrl=https://example.test/\r\n"
        "HostUrl=https://example.test/files/a.zip\r\n";

    std::vector<fs::path> archives{root / "marked.axar", root / "marked.zip"};
    axiom::create_archive({source}, archives[0], {});
    {
        axiom::ArchiveCreateRequest request;
        request.inputs = {source};
        request.archive_path = archives[1];
        const auto* zip = axiom::archive_provider_for_path(archives[1]);
        AXIOM_CHECK(zip != nullptr);
        zip->create(request);
    }
    if (const auto seven_zip = bundled_7z_for_tests()) {
        const fs::path seven = root / "marked.7z";
        const std::string command = "cd /d " + quote_for_command(root) + " && " +
                                    quote_for_command(*seven_zip) + " a -t7z " +
                                    quote_for_command(seven) + " src >nul 2>nul";
        if (std::system(command.c_str()) == 0) archives.push_back(seven);
    }
    for (const auto& archive : archives) write_stream(archive, "Zone.Identifier", downloaded);

    const auto extract = [&](const fs::path& archive, const fs::path& output,
                             axiom::ExtractOptions::MarkOfTheWeb policy) {
        const auto* provider = axiom::archive_provider_for_path(archive);
        AXIOM_CHECK(provider != nullptr);
        axiom::ExtractOptions options;
        options.mark_of_the_web = policy;
        options.operation = std::make_shared<axiom::OperationControl>();
        provider->extract_all(archive, output, options);
        for (const auto& warning : options.operation->warnings()) {
            std::cerr << archive.filename().string() << ": " << warning.path << ": "
                      << warning.message << '\n';
        }
        AXIOM_CHECK(options.operation->warnings().empty());
    };

    for (const auto& archive : archives) {
        const bool native = archive.extension() == ".axar";
        // Unmarked extraction first: its times are what the marked ones must
        // match (a ZIP keeps only two-second times, so not the source's).
        const auto off = root / ("off" + archive.extension().string());
        extract(archive, off, axiom::ExtractOptions::MarkOfTheWeb::off);
        AXIOM_CHECK(!read_stream(off / "src" / "notes.txt"));
        AXIOM_CHECK(!read_stream(off / "src" / "tool.exe"));

        const auto all = root / ("all" + archive.extension().string());
        extract(archive, all, axiom::ExtractOptions::MarkOfTheWeb::all);
        for (const char* name : {"notes.txt", "tool.exe", "claims-local.txt"}) {
            const auto file = all / "src" / name;
            AXIOM_CHECK(read_stream(file) == expected_mark);
            // The mark must not move the restored time.
            AXIOM_CHECK(write_time(file) == write_time(off / "src" / name));
            if (native) AXIOM_CHECK(write_time(file) == write_time(source / name));
        }
        AXIOM_CHECK(read_all(all / "src" / "notes.txt") == bytes_from_string("plain text"));

        const auto risky = root / ("risky" + archive.extension().string());
        extract(archive, risky, axiom::ExtractOptions::MarkOfTheWeb::risky);
        AXIOM_CHECK(read_stream(risky / "src" / "tool.exe") == expected_mark);
        AXIOM_CHECK(!read_stream(risky / "src" / "notes.txt"));
        // A stored mark claiming a local origin is not restored under a
        // downloaded archive, even where the policy adds none.
        if (native) AXIOM_CHECK(!read_stream(risky / "src" / "claims-local.txt"));

    }

    // An archive from the local machine, the intranet or trusted sites adds
    // nothing, and an unmarked one neither.
    const auto native_archive = archives[0];
    write_stream(native_archive, "Zone.Identifier", "[ZoneTransfer]\r\nZoneId=2\r\n");
    extract(native_archive, root / "trusted", axiom::ExtractOptions::MarkOfTheWeb::all);
    AXIOM_CHECK(!read_stream(root / "trusted" / "src" / "notes.txt"));
    DeleteFileW((native_archive.wstring() + L":Zone.Identifier").c_str());
    AXIOM_CHECK(!axiom::core::read_download_mark(native_archive));
    extract(native_archive, root / "unmarked", axiom::ExtractOptions::MarkOfTheWeb::all);
    AXIOM_CHECK(!read_stream(root / "unmarked" / "src" / "notes.txt"));
    // ... and there the file's own stored mark is restored as it was.
    AXIOM_CHECK(read_stream(root / "unmarked" / "src" / "claims-local.txt") ==
                std::string("[ZoneTransfer]\r\nZoneId=0\r\n"));

    // A mark that names no readable zone is honoured as an Internet mark, and
    // anything outside the three known keys is left behind.
    write_stream(native_archive, "Zone.Identifier", "garbage\r\nHostUrl=bad\x01value\r\n");
    AXIOM_CHECK(axiom::core::read_download_mark(native_archive) ==
                std::string("[ZoneTransfer]\r\nZoneId=3\r\n"));
    write_stream(native_archive, "Zone.Identifier", "[ZoneTransfer]\r\nZoneId=4\r\n");
    AXIOM_CHECK(axiom::core::read_download_mark(native_archive) ==
                std::string("[ZoneTransfer]\r\nZoneId=4\r\n"));

    AXIOM_CHECK(axiom::core::is_risky_download_type("Setup.EXE"));
    AXIOM_CHECK(axiom::core::is_risky_download_type("report.docm"));
    AXIOM_CHECK(axiom::core::is_risky_download_type("inner.iso"));
    AXIOM_CHECK(!axiom::core::is_risky_download_type("photo.jpg"));
    AXIOM_CHECK(!axiom::core::is_risky_download_type("README"));

    std::error_code error;
    fs::remove_all(root, error);
}

// Content search during the walk, in folders and inside archives.
void test_file_search_content_walk() {
    const auto root = make_temp_dir();
    const auto tree = root / "tree";
    fs::create_directories(tree / "docs");
    write_all(tree / "docs" / "hit.txt", bytes_from_string("line one\nthe Secret Word\n"));
    write_all(tree / "docs" / "miss.txt", bytes_from_string("nothing to see"));
    write_all(tree / "docs" / "hit.log", bytes_from_string("secret word, but not a .txt"));
    {
        std::vector<std::uint8_t> wide;
        for (const char c : std::string_view("UTF-16 secret word")) {
            wide.push_back(static_cast<std::uint8_t>(c));
            wide.push_back(0);
        }
        write_all(tree / "docs" / "wide.txt", wide);
    }
    std::vector<std::uint8_t> large(300000, 'z');
    const std::string phrase = "secret word";
    std::copy(phrase.begin(), phrase.end(), large.end() - static_cast<std::ptrdiff_t>(phrase.size()));
    write_all(tree / "docs" / "large.txt", large);

    const auto packed = root / "packed";
    fs::create_directories(packed);
    write_all(packed / "inside.txt", bytes_from_string("archived secret word"));
    write_all(packed / "other.txt", bytes_from_string("archived but unrelated"));
    axiom::create_archive({packed}, tree / "box.axar");
    {
        axiom::ArchiveCreateRequest request;
        request.inputs = {packed};
        request.archive_path = tree / "box.zip";
        axiom::archive_provider_for_path(request.archive_path)->create(request);
    }
    bool have_7z = false;
#if defined(_WIN32)
    if (const auto seven_zip = bundled_7z_for_tests()) {
        const std::string command = "cd /d " + quote_for_command(root) + " && " +
                                    quote_for_command(*seven_zip) + " a -t7z " +
                                    quote_for_command(tree / "box.7z") + " packed >nul 2>nul";
        have_7z = std::system(command.c_str()) == 0;
    }
#endif

    const auto filter = axiom::search::Query::compile(L"*.txt", {});
    AXIOM_CHECK(filter.has_value());
    axiom::search::WalkOptions options;
    options.search_archives = true;
    options.content = axiom::search::ContentPattern::compile(L"SECRET WORD", false);
    options.content_filter = &*filter;
    options.content_max_size = 100000;
    axiom::search::Index index;
    std::mutex lock;
    axiom::search::walk({tree}, options, {}, [&](axiom::search::Batch&& batch) {
        std::lock_guard guard(lock);
        index.append(std::move(batch));
    });
    std::set<std::wstring> found;
    std::map<std::wstring, axiom::search::ContentState> states;
    for (const auto& entry : index.entries()) {
        const std::wstring path = index.display_path(entry);
        states[path] = entry.content;
        if (entry.content == axiom::search::ContentState::found) found.insert(path);
    }
    const auto disk = [&](const fs::path& path) { return std::wstring(path.wstring()); };
    using State = axiom::search::ContentState;
    AXIOM_CHECK(found.contains(disk(tree / "docs" / "hit.txt")));
    AXIOM_CHECK(found.contains(disk(tree / "docs" / "wide.txt")));
    AXIOM_CHECK(states[disk(tree / "docs" / "miss.txt")] == State::absent);
    // Not a .txt: its name keeps it from being read at all.
    AXIOM_CHECK(states[disk(tree / "docs" / "hit.log")] == State::unchecked);
    AXIOM_CHECK(states[disk(tree / "docs" / "large.txt")] == State::skipped);
    AXIOM_CHECK(found.contains(disk(tree / "box.axar") + L" :: /packed/inside.txt"));
    AXIOM_CHECK(states[disk(tree / "box.axar") + L" :: /packed/other.txt"] == State::absent);
    AXIOM_CHECK(found.contains(disk(tree / "box.zip") + L" :: /packed/inside.txt"));
    AXIOM_CHECK(states[disk(tree / "box.zip") + L" :: /packed/other.txt"] == State::absent);
    if (have_7z) {
        AXIOM_CHECK(found.contains(disk(tree / "box.7z") + L" :: /packed/inside.txt"));
    }
    const std::size_t expected_found = have_7z ? 5u : 4u;
    AXIOM_CHECK(found.size() == expected_found);
    AXIOM_CHECK(index.content_skipped() == 1);

    std::error_code cleanup;
    fs::remove_all(root, cleanup);
}

void test_bundled_7z_provider_layer() {
    const auto seven_zip = bundled_7z_for_tests();
    if (!seven_zip) {
        return;
    }

    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source / "folder");
    const auto alpha = bytes_from_string("encrypted 7z alpha payload");
    const auto beta = bytes_from_string("encrypted 7z beta payload");
    write_all(source / "alpha.txt", alpha);
    write_all(source / "folder" / "beta.txt", beta);

    const auto archive = root / "encrypted.not7z";
    const std::string command =
        "cd /d " + quote_for_command(source) + " && " +
        quote_for_command(*seven_zip) +
        " a -t7z -psecret -mhe=on " + quote_for_command(archive) +
        " alpha.txt folder\\beta.txt >nul";
    AXIOM_CHECK(std::system(command.c_str()) == 0);

    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    AXIOM_CHECK(provider->info().format == axiom::ArchiveFormat::seven_z);

    const auto locked = provider->capabilities(archive);
    AXIOM_CHECK(locked.encryption);
    AXIOM_CHECK(locked.encrypted);
    AXIOM_CHECK(locked.directory_encrypted);

    const auto unlocked = provider->capabilities(archive, "secret");
    AXIOM_CHECK(unlocked.list);
    AXIOM_CHECK(unlocked.extract);
    AXIOM_CHECK(unlocked.test);
    AXIOM_CHECK(unlocked.selective_extract);
    AXIOM_CHECK(unlocked.packed_sizes);
    AXIOM_CHECK(unlocked.encrypted);

    const auto entries = provider->list(archive, "secret");
    const auto alpha_it = std::find_if(entries.begin(), entries.end(),
        [&](const axiom::ArchiveEntry& entry) {
            return entry.path == "alpha.txt";
        });
    AXIOM_CHECK(alpha_it != entries.end());
    AXIOM_CHECK(alpha_it->has_crc32);
    AXIOM_CHECK(alpha_it->crc32 == axiom::core::crc32(alpha));

    axiom::DecompressionOptions test_options;
    test_options.password = "secret";
    provider->test(archive, test_options);

    axiom::ExtractOptions extract_options;
    extract_options.password = "secret";
    const auto selected = root / "selected";
    provider->extract_selected(archive, {"alpha.txt"}, selected, extract_options);
    AXIOM_CHECK(read_all(selected / "alpha.txt") == alpha);
    AXIOM_CHECK(!fs::exists(selected / "folder" / "beta.txt"));

    std::vector<std::uint8_t> split_payload(8u * 1024u);
    for (std::size_t index = 0; index < split_payload.size(); ++index) {
        split_payload[index] =
            static_cast<std::uint8_t>((index * 131u + 17u) & 0xFFu);
    }
    write_all(source / "split.bin", split_payload);
    const auto split_archive = root / "split.7z";
    const std::string split_command =
        "cd /d " + quote_for_command(source) + " && " +
        quote_for_command(*seven_zip) +
        " a -t7z -mx0 -v1k " + quote_for_command(split_archive) +
        " split.bin >nul";
    AXIOM_CHECK(std::system(split_command.c_str()) == 0);

    const auto first_volume = root / "split.7z.001";
    AXIOM_CHECK(fs::exists(root / "split.7z.002"));
    const auto* split_provider =
        axiom::archive_provider_for_path(first_volume);
    AXIOM_CHECK(split_provider != nullptr);
    const auto split_entries = split_provider->list(first_volume);
    AXIOM_CHECK(std::any_of(
        split_entries.begin(), split_entries.end(),
        [](const axiom::ArchiveEntry& entry) {
            return entry.path == "split.bin" && !entry.is_directory;
        }));
    split_provider->test(first_volume);
    const auto split_destination = root / "split-extracted";
    split_provider->extract_all(first_volume, split_destination, {});
    AXIOM_CHECK(read_all(split_destination / "split.bin") == split_payload);

    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

void test_zip_aes256_encryption() {
    const auto root = make_temp_dir();
    const auto first = root / "alpha.txt";
    const auto second = root / "beta.bin";
    write_all(first, bytes_from_string("zip aes alpha payload"));
    write_all(second, bytes_from_string("zip aes beta payload"));

    const auto archive = root / "encrypted.zip";
    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);

    axiom::CompressionOptions options;
    options.password = "correct horse battery staple";
    provider->add_mapped({axiom::ArchiveInput{first, "folder/alpha.txt"},
                          axiom::ArchiveInput{second, "folder/beta.bin"}},
                         archive, options);

    mz_zip_archive zip{};
    mz_zip_zero_struct(&zip);
    AXIOM_CHECK(mz_zip_reader_init_file(&zip, archive.string().c_str(), 0));
    mz_zip_archive_file_stat stat{};
    AXIOM_CHECK(mz_zip_reader_file_stat(&zip, 0, &stat));
    AXIOM_CHECK(stat.m_is_encrypted != 0);
    AXIOM_CHECK(stat.m_method == 99);
    AXIOM_CHECK(mz_zip_reader_end(&zip));

    const auto listed = provider->list(archive);
    AXIOM_CHECK(listed.size() == 2);
    AXIOM_CHECK(std::all_of(listed.begin(), listed.end(), [](const axiom::ArchiveEntry& entry) {
        return !entry.is_directory && entry.packed_size.has_value();
    }));

    const auto locked_caps = provider->capabilities(archive);
    AXIOM_CHECK(locked_caps.list);
    AXIOM_CHECK(locked_caps.encryption);
    AXIOM_CHECK(locked_caps.encrypted);
    AXIOM_CHECK(!locked_caps.extract);
    AXIOM_CHECK(!locked_caps.test);
    AXIOM_CHECK(!locked_caps.selective_extract);
    AXIOM_CHECK(!locked_caps.update);

    const auto unlocked_caps = provider->capabilities(archive, options.password);
    AXIOM_CHECK(unlocked_caps.extract);
    AXIOM_CHECK(unlocked_caps.test);
    AXIOM_CHECK(unlocked_caps.selective_extract);
    AXIOM_CHECK(!unlocked_caps.update);

    bool failed_without_password = false;
    try {
        provider->test(archive);
    } catch (const std::exception&) {
        failed_without_password = true;
    }
    AXIOM_CHECK(failed_without_password);

    axiom::DecompressionOptions test_options;
    test_options.password = options.password;
    provider->test(archive, test_options);

    axiom::ExtractOptions wrong_options;
    wrong_options.password = "wrong password";
    bool failed_wrong_password = false;
    try {
        provider->extract_selected(archive, {"folder/alpha.txt"}, root / "wrong",
                                   wrong_options);
    } catch (const std::exception&) {
        failed_wrong_password = true;
    }
    AXIOM_CHECK(failed_wrong_password);

    axiom::ExtractOptions extract_options;
    extract_options.password = options.password;
    const auto selected = root / "selected";
    provider->extract_selected(archive, {"folder/alpha.txt"}, selected, extract_options);
    AXIOM_CHECK(read_all(selected / "folder" / "alpha.txt") ==
                bytes_from_string("zip aes alpha payload"));
    AXIOM_CHECK(!fs::exists(selected / "folder" / "beta.bin"));

    const auto full = root / "full";
    provider->extract_all(archive, full, extract_options);
    AXIOM_CHECK(read_all(full / "folder" / "alpha.txt") ==
                bytes_from_string("zip aes alpha payload"));
    AXIOM_CHECK(read_all(full / "folder" / "beta.bin") ==
                bytes_from_string("zip aes beta payload"));

#if defined(_WIN32)
    if (const auto seven_zip = bundled_7z_for_tests()) {
        const std::wstring command = L"call \"" + seven_zip->wstring() +
            L"\" t -p\"correct horse battery staple\" \"" +
            archive.wstring() + L"\" >nul 2>nul";
        AXIOM_CHECK(_wsystem(command.c_str()) == 0);
    }

    const auto split_archive = root / "encrypted-split.zip";
    fs::copy_file(archive, split_archive);
    axiom::create_zip_volumes(split_archive, 160);
    AXIOM_CHECK(fs::exists(root / "encrypted-split.z01"));
    const auto split_caps = provider->capabilities(split_archive, options.password);
    AXIOM_CHECK(split_caps.encrypted);
    AXIOM_CHECK(split_caps.extract);
    AXIOM_CHECK(split_caps.is_multi_volume);
    AXIOM_CHECK(!split_caps.can_create_volumes);
    AXIOM_CHECK(!split_caps.update);
    provider->test(split_archive, test_options);
    const auto split_full = root / "split-full";
    provider->extract_all(split_archive, split_full, extract_options);
    AXIOM_CHECK(read_all(split_full / "folder" / "alpha.txt") ==
                bytes_from_string("zip aes alpha payload"));
    AXIOM_CHECK(read_all(split_full / "folder" / "beta.bin") ==
                bytes_from_string("zip aes beta payload"));
#endif

    std::error_code ec;
    fs::remove_all(root, ec);
}

void add_zip_data_descriptors_for_test(const fs::path& archive) {
    constexpr std::uint32_t kLocal = 0x04034b50u;
    constexpr std::uint32_t kCentral = 0x02014b50u;
    constexpr std::uint32_t kEocd = 0x06054b50u;
    constexpr std::uint32_t kDescriptor = 0x08074b50u;
    constexpr std::uint16_t kEncrypted = 0x0001u;
    constexpr std::uint16_t kDataDescriptor = 0x0008u;
    constexpr std::uint16_t kAesMethod = 99u;

    struct Entry {
        std::size_t central_offset = 0;
        std::uint32_t old_local_offset = 0;
        std::uint32_t new_local_offset = 0;
        std::uint32_t compressed_size = 0;
        std::uint32_t uncompressed_size = 0;
    };

    const auto input = read_all(archive);
    AXIOM_CHECK(input.size() >= 22);
    std::size_t eocd_offset = input.size() - 22;
    while (test_read_le32(input, eocd_offset) != kEocd) {
        AXIOM_CHECK(eocd_offset > 0);
        --eocd_offset;
    }
    AXIOM_CHECK(eocd_offset < input.size() && test_read_le32(input, eocd_offset) == kEocd);
    const std::uint16_t total_entries = test_read_le16(input, eocd_offset + 10);
    const std::uint32_t cd_size = test_read_le32(input, eocd_offset + 12);
    const std::uint32_t cd_offset = test_read_le32(input, eocd_offset + 16);
    AXIOM_CHECK(cd_offset + cd_size <= eocd_offset);

    std::vector<Entry> entries;
    std::size_t pos = cd_offset;
    for (std::uint16_t i = 0; i < total_entries; ++i) {
        AXIOM_CHECK(pos + 46 <= cd_offset + cd_size);
        AXIOM_CHECK(test_read_le32(input, pos) == kCentral);
        const std::uint16_t flags = test_read_le16(input, pos + 8);
        const std::uint16_t method = test_read_le16(input, pos + 10);
        const std::uint16_t name_size = test_read_le16(input, pos + 28);
        const std::uint16_t extra_size = test_read_le16(input, pos + 30);
        const std::uint16_t comment_size = test_read_le16(input, pos + 32);
        AXIOM_CHECK((flags & kEncrypted) != 0);
        AXIOM_CHECK(method == kAesMethod);
        entries.push_back(Entry{pos,
                                test_read_le32(input, pos + 42),
                                0,
                                test_read_le32(input, pos + 20),
                                test_read_le32(input, pos + 24)});
        pos += 46u + name_size + extra_size + comment_size;
    }
    AXIOM_CHECK(pos == cd_offset + cd_size);
    std::sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        return left.old_local_offset < right.old_local_offset;
    });

    std::vector<std::uint8_t> output;
    output.reserve(input.size() + entries.size() * 16);
    std::size_t cursor = 0;
    for (auto& entry : entries) {
        const std::size_t local_offset = entry.old_local_offset;
        AXIOM_CHECK(local_offset >= cursor && local_offset + 30 <= cd_offset);
        AXIOM_CHECK(test_read_le32(input, local_offset) == kLocal);
        const std::uint16_t name_size = test_read_le16(input, local_offset + 26);
        const std::uint16_t extra_size = test_read_le16(input, local_offset + 28);
        const std::size_t data_offset = local_offset + 30u + name_size + extra_size;
        const std::size_t data_end = data_offset + entry.compressed_size;
        AXIOM_CHECK(data_end <= cd_offset);

        entry.new_local_offset = static_cast<std::uint32_t>(output.size());
        output.insert(output.end(),
                      input.begin() + static_cast<std::ptrdiff_t>(cursor),
                      input.begin() + static_cast<std::ptrdiff_t>(data_end));
        test_write_le16(output, entry.new_local_offset + 6,
                        static_cast<std::uint16_t>(
                            test_read_le16(output, entry.new_local_offset + 6) |
                            kDataDescriptor));
        const std::size_t descriptor_offset = output.size();
        output.resize(output.size() + 16);
        test_write_le32(output, descriptor_offset, kDescriptor);
        test_write_le32(output, descriptor_offset + 4, 0);
        test_write_le32(output, descriptor_offset + 8, entry.compressed_size);
        test_write_le32(output, descriptor_offset + 12, entry.uncompressed_size);
        cursor = data_end;
    }
    output.insert(output.end(),
                  input.begin() + static_cast<std::ptrdiff_t>(cursor),
                  input.begin() + static_cast<std::ptrdiff_t>(cd_offset));

    const std::uint32_t new_cd_offset = static_cast<std::uint32_t>(output.size());
    std::vector<std::uint8_t> central(input.begin() + static_cast<std::ptrdiff_t>(cd_offset),
                                      input.begin() + static_cast<std::ptrdiff_t>(cd_offset + cd_size));
    for (const auto& entry : entries) {
        const std::size_t rel = entry.central_offset - cd_offset;
        test_write_le16(central, rel + 8,
                        static_cast<std::uint16_t>(
                            test_read_le16(central, rel + 8) | kDataDescriptor));
        test_write_le32(central, rel + 42, entry.new_local_offset);
    }
    output.insert(output.end(), central.begin(), central.end());

    std::vector<std::uint8_t> tail(input.begin() + static_cast<std::ptrdiff_t>(eocd_offset),
                                  input.end());
    test_write_le32(tail, 16, new_cd_offset);
    output.insert(output.end(), tail.begin(), tail.end());
    write_all(archive, output);
}

void test_zip_aes_data_descriptor_compatibility() {
    const auto root = make_temp_dir();
    const auto first = root / "alpha.txt";
    const auto second = root / "beta.bin";
    write_all(first, bytes_from_string("zip aes descriptor alpha"));
    write_all(second, bytes_from_string("zip aes descriptor beta"));

    const auto archive = root / "external-style-aes.zip";
    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);

    axiom::CompressionOptions options;
    options.password = "descriptor password";
    provider->add_mapped({axiom::ArchiveInput{first, "folder/alpha.txt"},
                          axiom::ArchiveInput{second, "folder/beta.bin"}},
                         archive, options);
    add_zip_data_descriptors_for_test(archive);

    const auto listed = provider->list(archive);
    AXIOM_CHECK(listed.size() == 2);
    AXIOM_CHECK(provider->capabilities(archive, options.password).extract);

    axiom::DecompressionOptions test_options;
    test_options.password = options.password;
    provider->test(archive, test_options);

    axiom::ExtractOptions extract_options;
    extract_options.password = options.password;
    const auto out = root / "out";
    provider->extract_all(archive, out, extract_options);
    AXIOM_CHECK(read_all(out / "folder" / "alpha.txt") ==
                bytes_from_string("zip aes descriptor alpha"));
    AXIOM_CHECK(read_all(out / "folder" / "beta.bin") ==
                bytes_from_string("zip aes descriptor beta"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_zip_zipcrypto_compatibility() {
#if defined(_WIN32)
    const auto seven_zip = bundled_7z_for_tests();
    if (!seven_zip) return;

    const auto root = make_temp_dir();
    const auto source = root / "zipcrypto-source.bin";
    const auto payload = bytes_from_string("traditional zip encryption payload");
    write_all(source, payload);
    const auto archive = root / "zipcrypto.zip";

    // Create the fixture independently so this covers Axiom's streaming
    // ZipCrypto reader, including the password-verifier header.
    const std::wstring command = L"call \"" + seven_zip->wstring() +
        L"\" a -tzip -p\"traditional password\" -mem=ZipCrypto \"" +
        archive.wstring() + L"\" \"" + source.wstring() + L"\" >nul 2>nul";
    AXIOM_CHECK(_wsystem(command.c_str()) == 0);

    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    const auto entries = provider->list(archive);
    AXIOM_CHECK(entries.size() == 1);

    axiom::DecompressionOptions test_options;
    test_options.password = "traditional password";
    provider->test(archive, test_options);
    test_options.password = "wrong password";
    expect_throws([&] { provider->test(archive, test_options); });

    axiom::ExtractOptions extract_options;
    extract_options.password = "traditional password";
    const auto output = root / "zipcrypto-output";
    provider->extract_all(archive, output, extract_options);
    AXIOM_CHECK(read_all(output / fs::path(entries.front().path)) == payload);

    std::error_code error;
    fs::remove_all(root, error);
#endif
}

// Symlinks are archived as links (target stored, not followed) and recreated on
// extract. Creating a symlink can require privilege (Windows without Developer
// Mode), so the test skips itself when the OS refuses rather than failing.
void test_archive_symlinks() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "real.txt", bytes_from_string("the real file"));

    std::error_code ec;
    fs::create_symlink("real.txt", src / "link.txt", ec);
    if (ec) {
        // No privilege to create symlinks here; nothing to test.
        fs::remove_all(root, ec);
        return;
    }

    const auto archive = root / "links.axar";
    axiom::create_archive({src}, archive, {});

    const auto entries = axiom::list_archive(archive);
    bool saw_link = false;
    for (const auto& entry : entries) {
        if (entry.path == "src/link.txt") {
            saw_link = true;
            AXIOM_CHECK(entry.is_symlink);
            AXIOM_CHECK(!entry.is_directory);
            AXIOM_CHECK(entry.link_target == "real.txt");
        }
    }
    AXIOM_CHECK(saw_link);
    axiom::test_archive(archive);  // a symlink entry must not break verification

    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});
    const auto extracted = dest / "src" / "link.txt";
    AXIOM_CHECK(fs::is_symlink(fs::symlink_status(extracted, ec)));
    AXIOM_CHECK(fs::read_symlink(extracted, ec) == fs::path("real.txt"));
    // The link still resolves to the real content beside it.
    AXIOM_CHECK(read_all(extracted) == bytes_from_string("the real file"));

    const auto selected = root / "selected";
    axiom::extract_entries(archive, {"src/link.txt"}, selected, {});
    AXIOM_CHECK(fs::is_symlink(fs::symlink_status(selected / "src" / "link.txt", ec)));
    AXIOM_CHECK(fs::read_symlink(selected / "src" / "link.txt", ec) == fs::path("real.txt"));
    AXIOM_CHECK(!fs::exists(selected / "src" / "real.txt"));

    fs::remove_all(root, ec);
}

// Two paths to one inode are stored once (canonical file + a hardlink entry) and
// re-linked on extract. Hard links need no privilege on NTFS/most POSIX FSes, so
// this exercises the full path; it skips only if the FS refuses the link.
void test_archive_hardlinks() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto payload = bytes_from_string("shared inode payload, stored exactly once");
    write_all(src / "a.txt", payload);

    std::error_code ec;
    fs::create_hard_link(src / "a.txt", src / "b.txt", ec);
    if (ec) {
        fs::remove_all(root, ec);
        return;  // filesystem does not support hard links here
    }

    const auto archive = root / "hard.axar";
    axiom::create_archive({src}, archive, {});

    const auto entries = axiom::list_archive(archive);
    int files = 0, hardlinks = 0;
    std::string link_target;
    std::string hardlink_path;
    for (const auto& entry : entries) {
        if (entry.is_hardlink) {
            ++hardlinks;
            link_target = entry.link_target;
            hardlink_path = entry.path;
            AXIOM_CHECK(!entry.is_directory && !entry.is_symlink);
        } else if (!entry.is_directory) {
            ++files;
        }
    }
    // Exactly one of the pair is stored as bytes; the other references it.
    AXIOM_CHECK(files == 1);
    AXIOM_CHECK(hardlinks == 1);
    AXIOM_CHECK(link_target == "src/a.txt" || link_target == "src/b.txt");
    axiom::test_archive(archive);

    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});
    AXIOM_CHECK(read_all(dest / "src" / "a.txt") == payload);
    AXIOM_CHECK(read_all(dest / "src" / "b.txt") == payload);
    // The extracted pair should once again share one inode.
    AXIOM_CHECK(fs::hard_link_count(dest / "src" / "a.txt", ec) == 2);

    // Selecting only the hardlink must still produce its bytes without exposing the
    // unselected canonical path in the destination.
    const auto selected = root / "selected";
    axiom::extract_entries(archive, {hardlink_path}, selected, {});
    AXIOM_CHECK(read_all(selected / fs::path(hardlink_path)) == payload);
    AXIOM_CHECK(!fs::exists(selected / fs::path(link_target)));

    const std::string moved_target = "src/canonical-moved.txt";
    axiom::move_archive_entries(archive, {{link_target, moved_target}}, {});
    bool updated_link = false;
    for (const auto& entry : axiom::list_archive(archive)) {
        if (entry.path == hardlink_path) {
            updated_link = entry.is_hardlink && entry.link_target == moved_target;
        }
    }
    AXIOM_CHECK(updated_link);
    const auto moved = root / "moved";
    axiom::extract_archive(archive, moved, {});
    AXIOM_CHECK(read_all(moved / fs::path(moved_target)) == payload);
    AXIOM_CHECK(read_all(moved / fs::path(hardlink_path)) == payload);

    // A mapped synchronize scan sees every filesystem hard-link name as a
    // regular file, while AXAR stores the later name as an internal hard-link
    // entry. That representation change must not be rejected as a path-type
    // conflict.
    const auto sync_archive = root / "hard-sync.axar";
    axiom::create_archive({src}, sync_archive, {});
    axiom::sync_archive(
        std::vector<axiom::ArchiveInput>{{src, "src"}}, sync_archive, {});
    axiom::test_archive(sync_archive);
    const auto synced = root / "hard-sync-out";
    axiom::extract_archive(sync_archive, synced, {});
    AXIOM_CHECK(read_all(synced / "src" / "a.txt") == payload);
    AXIOM_CHECK(read_all(synced / "src" / "b.txt") == payload);

    fs::remove_all(root, ec);
}

void test_axar_seekable_extraction() {
    const auto root = make_temp_dir();
    const auto source = root / "src";
    fs::create_directories(source);

    std::vector<std::uint8_t> tiny(16u << 10, 0x41);
    std::vector<std::uint8_t> bulk(8u << 20);
    for (std::size_t i = 0; i < bulk.size(); ++i) {
        bulk[i] = static_cast<std::uint8_t>('A' + ((i / 97) % 19));
    }
    write_all(source / "tiny.txt", tiny);
    write_all(source / "bulk.txt", bulk);

    axiom::CompressionOptions options;
    options.block_size = 1u << 20;
    options.thread_count = 4;
    options.force_parallel_blocks = true;
    options.enable_file_filters = false;
    const auto archive = root / "seekable.axar";
    axiom::create_archive({source}, archive, options);

    const auto listed = axiom::list_archive(archive);
    const auto tiny_entry = std::find_if(
        listed.begin(), listed.end(), [](const auto& entry) {
            return entry.path == "src/tiny.txt";
        });
    AXIOM_CHECK(tiny_entry != listed.end());
    AXIOM_CHECK(!tiny_entry->subframes.empty());
    std::uint64_t mapped_bytes = 0;
    for (const auto& frame : tiny_entry->subframes) {
        AXIOM_CHECK(frame.uncompressed_size > 0);
        AXIOM_CHECK(frame.compressed_size > 0);
        mapped_bytes += frame.uncompressed_size;
    }
    AXIOM_CHECK(mapped_bytes >= tiny.size());

    const auto selected_control = std::make_shared<axiom::OperationControl>();
    axiom::ExtractOptions selected_options;
    selected_options.thread_count = 1;
    selected_options.operation = selected_control;
    const auto selected = root / "selected";
    axiom::extract_entries(archive, {"src/tiny.txt"}, selected, selected_options);
    AXIOM_CHECK(read_all(selected / "src" / "tiny.txt") == tiny);
    const auto selected_progress = selected_control->latest_progress();
    AXIOM_CHECK(selected_progress.has_value());
    AXIOM_CHECK(selected_progress->archive_bytes_read > 0);
    AXIOM_CHECK(selected_progress->archive_bytes_read < fs::file_size(archive));

    const auto full_control = std::make_shared<axiom::OperationControl>();
    axiom::ExtractOptions full_options;
    full_options.thread_count = 1;
    full_options.operation = full_control;
    const auto full = root / "full";
    axiom::extract_archive(archive, full, full_options);
    AXIOM_CHECK(read_all(full / "src" / "tiny.txt") == tiny);
    AXIOM_CHECK(read_all(full / "src" / "bulk.txt") == bulk);
    const auto full_progress = full_control->latest_progress();
    AXIOM_CHECK(full_progress.has_value());
    AXIOM_CHECK(full_progress->archive_bytes_read >
                selected_progress->archive_bytes_read);

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_axar_version_fixtures_and_validation() {
    const auto root = make_temp_dir();
    const auto v4 = root / "golden-v4.axar";
    const auto v5 = root / "golden-v5.axar";
    const auto bad = root / "bad.axar";

    const auto v4_bytes = read_hex_fixture("axar_v4_empty.hex");
    write_all(v4, v4_bytes);
    AXIOM_CHECK(axiom::list_archive(v4).empty());
    axiom::test_archive(v4);

    const auto v5_bytes = read_hex_fixture("axar_v5_capture_report.hex");
    write_all(v5, v5_bytes);
    AXIOM_CHECK(axiom::list_archive(v5).empty());
    const auto report = axiom::archive_capture_report(v5);
    AXIOM_CHECK(!report.complete);
    AXIOM_CHECK(report.warnings.size() == 1);
    AXIOM_CHECK(report.warnings.front().path == "source.bin");
    AXIOM_CHECK(report.warnings.front().message == "read failed");
    axiom::test_archive(v5);

    // The reserved header word is part of the fixed compatibility contract.
    {
        auto bytes = v4_bytes;
        bytes[12] = 1;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // Unknown required flags must never be silently downgraded to v4 behavior.
    {
        auto bytes = v4_bytes;
        bytes[11] = 0x01;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // A v4 header cannot claim a v5-only required feature.
    {
        auto bytes = v4_bytes;
        bytes[10] = 0x04;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    {
        auto bytes = v4_bytes;
        bytes[10] = 0x08;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // Live deduplication is v5 and requires both its table and persisted profile.
    {
        auto bytes = v5_bytes;
        bytes[10] |= 0x80;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // The unknown archive-level TLV in the v5 fixture is skipped by length.
    // Expanding that length past the directory must instead be rejected.
    {
        auto bytes = v5_bytes;
        bytes[25] = 0x7F;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // Truncation at the footer is rejected before any archive state is exposed.
    {
        auto bytes = v5_bytes;
        bytes.pop_back();
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }

    // A ten-byte varint whose final payload contains more than bit 63 must be
    // rejected instead of wrapping into a small directory count or length.
    {
        std::vector<std::uint8_t> bytes(v4_bytes.begin(), v4_bytes.begin() + 16);
        for (int index = 0; index < 9; ++index) bytes.push_back(0x80);
        bytes.push_back(0x02);
        const auto footer_offset = bytes.size();
        bytes.resize(footer_offset + 24);
        store_le(bytes, footer_offset, 16, 8);
        store_le(bytes, footer_offset + 8, 10, 8);
        std::copy(v4_bytes.end() - 8, v4_bytes.end(), bytes.begin() + footer_offset + 16);
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }

    // Count fields in archive-level manifests must be bounded by the payload
    // before they can drive a large vector allocation. This is a minimal AXAR
    // carrying a snapshot count that previously attempted a multi-gigabyte
    // EntryRec reservation despite having no entry bodies.
    {
        const auto append_vint = [](std::vector<std::uint8_t>& bytes,
                                    std::uint64_t value) {
            while (value >= 0x80) {
                bytes.push_back(static_cast<std::uint8_t>(value) | 0x80u);
                value >>= 7;
            }
            bytes.push_back(static_cast<std::uint8_t>(value));
        };
        const auto make_archive_with_extra = [&](std::uint64_t record_type,
                                                 const std::vector<std::uint8_t>& payload) {
            std::vector<std::uint8_t> directory;
            append_vint(directory, 0);  // block count
            append_vint(directory, 0);  // entry count
            append_vint(directory, 1);  // archive extra count
            append_vint(directory, record_type);
            append_vint(directory, payload.size());
            directory.insert(directory.end(), payload.begin(), payload.end());

            std::vector<std::uint8_t> bytes(v4_bytes.begin(), v4_bytes.begin() + 16);
            bytes.insert(bytes.end(), directory.begin(), directory.end());
            const auto footer_offset = bytes.size();
            bytes.resize(footer_offset + 24);
            store_le(bytes, footer_offset, 16, 8);
            store_le(bytes, footer_offset + 8, directory.size(), 8);
            std::copy(axiom::kArchiveMagic.begin(), axiom::kArchiveMagic.end(),
                      bytes.begin() + static_cast<std::ptrdiff_t>(footer_offset + 16));
            return bytes;
        };

        std::vector<std::uint8_t> snapshot_payload;
        append_vint(snapshot_payload, 1);  // snapshot manifest version
        append_vint(snapshot_payload, 1);  // snapshot count
        append_vint(snapshot_payload, 1);  // snapshot name length
        snapshot_payload.push_back('s');
        append_vint(snapshot_payload, 1);  // generation
        snapshot_payload.insert(snapshot_payload.end(), 8, 0);
        append_vint(snapshot_payload, std::uint64_t{1} << 24);
        write_all(bad, make_archive_with_extra(8, snapshot_payload));
        expect_throws([&] { (void)axiom::list_archive(bad); });

        std::vector<std::uint8_t> chunk_table_payload;
        append_vint(chunk_table_payload, 1);  // chunk-table version
        append_vint(chunk_table_payload, 0);  // flags
        append_vint(chunk_table_payload, std::uint64_t{1} << 24);
        write_all(bad, make_archive_with_extra(7, chunk_table_payload));
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Golden archives for every profile the 1.0 format freeze covers. Each was
// written by the release that froze the format, and every later reader must
// keep opening it byte for byte. A failure here means a format change broke the
// compatibility promise: regenerating the fixture would hide the exact
// regression it exists to catch.
void test_format_freeze_golden_profiles() {
    struct GoldenProfile {
        const char* fixture;
        std::uint16_t version;
        std::uint16_t flags;
        const char* password;
        bool snapshot_repository;
    };
    constexpr GoldenProfile kProfiles[] = {
        {"axar_v4_empty.hex", 4, 0x0000, "", false},
        {"axar_v5_capture_report.hex", 5, 0x0004, "", false},
        {"axar_v5_extended_metadata.hex", 5, 0x0008, "", false},
        {"axar_v5_encryption_v2.hex", 5, 0x0018, "hunter2", false},
        {"axar_v5_live_dedup.hex", 5, 0x008E, "", false},
        {"axar_v5_snapshot_chunk_table.hex", 5, 0x0028, "", true},
    };

    const auto root = make_temp_dir();
    for (const auto& profile : kProfiles) {
        const auto bytes = read_hex_fixture(profile.fixture);
        const auto archive = root / profile.fixture;
        write_all(archive, bytes);

        // The header carries the frozen part of the contract: magic, container
        // version, and the exact required-flag set, with the reserved word
        // still zero.
        AXIOM_CHECK(bytes.size() > 16);
        AXIOM_CHECK(std::memcmp(bytes.data(), "AXIOMAR", 8) == 0);
        const auto version = static_cast<std::uint16_t>(bytes[8] | (bytes[9] << 8));
        const auto flags = static_cast<std::uint16_t>(bytes[10] | (bytes[11] << 8));
        const auto reserved = static_cast<std::uint32_t>(
            bytes[12] | (bytes[13] << 8) | (bytes[14] << 16) | (bytes[15] << 24));
        AXIOM_CHECK(version == profile.version);
        AXIOM_CHECK(flags == profile.flags);
        AXIOM_CHECK(reserved == 0);

        // And each one still opens and verifies.
        (void)axiom::list_archive(archive, profile.password);
        if (profile.snapshot_repository) {
            AXIOM_CHECK(!axiom::list_archive_snapshots(archive, profile.password).empty());
        } else {
            axiom::DecompressionOptions decompression;
            decompression.password = profile.password;
            axiom::test_archive(archive, decompression);
        }
    }
}

// Opening an archive for browsing asks one provider call for the capabilities
// and the entries, instead of a capability probe and a listing that each read
// the directory again. The saving is only legitimate if the combined answer is
// identical, so compare the two directly — including a deduplicated archive,
// whose required flags are what the capability probe reports on.
void test_archive_open_matches_separate_queries() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);
    write_all(source / "a.txt", bytes_from_string("open equivalence " + std::string(500, 'a')));
    write_all(source / "b.bin", bytes_from_string("second entry " + std::string(500, 'b')));

    struct Case {
        const char* name;
        bool dedup;
    };
    constexpr Case kCases[] = {{"plain.axar", false}, {"dedup.axar", true}};

    for (const auto& test_case : kCases) {
        const auto archive = root / test_case.name;
        axiom::CompressionOptions options;
        options.enable_content_dedup = test_case.dedup;
        axiom::create_archive({source}, archive, options);

        const auto* provider = axiom::archive_provider_for_path(archive);
        AXIOM_CHECK(provider != nullptr);

        const auto probed = provider->capabilities(archive);
        const auto listed = provider->list(archive);
        const auto combined = provider->open(archive);

        AXIOM_CHECK(combined.capabilities.snapshot_repository == probed.snapshot_repository);
        AXIOM_CHECK(combined.capabilities.deduplicated_archive == probed.deduplicated_archive);
        AXIOM_CHECK(combined.capabilities.encrypted == probed.encrypted);
        AXIOM_CHECK(combined.capabilities.directory_encrypted == probed.directory_encrypted);
        AXIOM_CHECK(combined.capabilities.locked == probed.locked);
        AXIOM_CHECK(combined.capabilities.update == probed.update);
        AXIOM_CHECK(combined.capabilities.delete_entries == probed.delete_entries);
        AXIOM_CHECK(combined.capabilities.move_entries == probed.move_entries);
        AXIOM_CHECK(combined.capabilities.is_multi_volume == probed.is_multi_volume);
        AXIOM_CHECK(combined.capabilities.create == probed.create);

        AXIOM_CHECK(combined.entries.size() == listed.size());
        for (std::size_t index = 0; index < listed.size(); ++index) {
            AXIOM_CHECK(combined.entries[index].path == listed[index].path);
            AXIOM_CHECK(combined.entries[index].size == listed[index].size);
            AXIOM_CHECK(combined.entries[index].packed_size == listed[index].packed_size);
            AXIOM_CHECK(combined.entries[index].crc32 == listed[index].crc32);
            AXIOM_CHECK(combined.entries[index].is_directory == listed[index].is_directory);
            AXIOM_CHECK(combined.entries[index].chunk_count == listed[index].chunk_count);
        }
    }

    // The deduplicated archive must actually have exercised that profile, or the
    // comparison above proved nothing about the flags it was written for.
    const auto* dedup_provider = axiom::archive_provider_for_path(root / "dedup.axar");
    AXIOM_CHECK(dedup_provider != nullptr);
    AXIOM_CHECK(dedup_provider->open(root / "dedup.axar").capabilities.deduplicated_archive);
}

// add_to_archive appends new files (reusing existing compressed blocks) and an
// added path replaces the existing entry of the same name.
void test_archive_add() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto a = bytes_from_string("first file content " + std::string(2000, 'x'));
    write_all(src / "a.txt", a);

    const auto archive = root / "a.axar";
    axiom::create_archive({src}, archive, {});
    const auto first_generation = read_all(archive);

    // Append a brand-new file in a separate directory.
    const auto more = root / "more";
    fs::create_directories(more);
    const auto b = bytes_from_string("second file " + std::string(3000, 'y'));
    write_all(more / "b.txt", b);
    axiom::add_to_archive({more}, archive, {});
    axiom::test_archive(archive);
    const auto second_generation = read_all(archive);
    AXIOM_CHECK(second_generation.size() > first_generation.size());
    AXIOM_CHECK(std::equal(first_generation.begin(), first_generation.end(),
                           second_generation.begin()));
    const auto generation_marker = std::string("AXIOMGF\0", 8);
    const auto generation_offset = find_bytes(second_generation, generation_marker);
    AXIOM_CHECK(generation_offset > first_generation.size());
    AXIOM_CHECK(test_read_le16(second_generation, generation_offset + 8) == 1);
    AXIOM_CHECK(test_read_le32(second_generation, generation_offset + 12) == 64);
    AXIOM_CHECK(test_read_le64(second_generation, generation_offset + 16) == 1);
    AXIOM_CHECK(test_read_le64(second_generation, generation_offset + 24) != 0);

    // A torn tail after a complete generation is ignored. An invalid newer
    // generation extension must not hide the last valid footer either.
    auto torn = second_generation;
    torn.insert(torn.end(), 137, 0xA5);
    const auto torn_archive = root / "torn.axar";
    write_all(torn_archive, torn);
    axiom::test_archive(torn_archive);

    auto invalid_generation = second_generation;
    const auto invalid_extension_offset = invalid_generation.size();
    invalid_generation.resize(invalid_generation.size() + 64, 0);
    std::copy(generation_marker.begin(), generation_marker.end(),
              invalid_generation.begin() +
                  static_cast<std::ptrdiff_t>(invalid_extension_offset));
    store_le(invalid_generation, invalid_extension_offset + 8, 99, 2);
    store_le(invalid_generation, invalid_extension_offset + 12, 64, 4);
    const auto invalid_footer_offset = invalid_generation.size();
    invalid_generation.resize(invalid_generation.size() + 24, 0);
    store_le(invalid_generation, invalid_footer_offset, invalid_extension_offset, 8);
    store_le(invalid_generation, invalid_footer_offset + 8, 0, 8);
    std::copy(axiom::kArchiveMagic.begin(), axiom::kArchiveMagic.end(),
              invalid_generation.begin() + invalid_footer_offset + 16);
    const auto invalid_generation_archive = root / "invalid-generation.axar";
    write_all(invalid_generation_archive, invalid_generation);
    axiom::test_archive(invalid_generation_archive);

    {
        bool has_a = false, has_b = false;
        for (const auto& e : axiom::list_archive(archive)) {
            has_a = has_a || e.path == "src/a.txt";
            has_b = has_b || e.path == "more/b.txt";
        }
        AXIOM_CHECK(has_a && has_b);
        const auto dest = root / "out";
        axiom::extract_archive(archive, dest, {});
        AXIOM_CHECK(read_all(dest / "src" / "a.txt") == a);
        AXIOM_CHECK(read_all(dest / "more" / "b.txt") == b);
    }

    // Re-adding src with changed content replaces the existing src/a.txt in place.
    const auto a2 = bytes_from_string("REPLACED content, different length");
    write_all(src / "a.txt", a2);
    axiom::add_to_archive({src}, archive, {});
    axiom::test_archive(archive);

    int count_a = 0;
    for (const auto& e : axiom::list_archive(archive)) {
        count_a += (e.path == "src/a.txt") ? 1 : 0;
    }
    AXIOM_CHECK(count_a == 1);  // replaced, not duplicated

    const auto dest2 = root / "out2";
    axiom::extract_archive(archive, dest2, {});
    AXIOM_CHECK(read_all(dest2 / "src" / "a.txt") == a2);
    AXIOM_CHECK(read_all(dest2 / "more" / "b.txt") == b);  // earlier add untouched

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_content_reuse() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);

    // A deterministic high-entropy payload makes the saved block range visible
    // to the reuse counters without relying on a particular codec ratio.
    std::vector<std::uint8_t> payload(256u << 10);
    std::uint32_t state = 0xA71C0DEDu;
    for (auto& byte : payload) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(state >> 24);
    }
    const auto original = src / "original.bin";
    const auto duplicate = root / "duplicate.bin";
    write_all(original, payload);
    write_all(duplicate, payload);

    const auto archive = root / "reuse.axar";
    axiom::create_archive({original}, archive, {});

    auto add_operation = std::make_shared<axiom::OperationControl>();
    axiom::CompressionOptions add_options;
    add_options.operation = add_operation;
    axiom::add_to_archive(
        std::vector<axiom::ArchiveInput>{{duplicate, "copies/duplicate.bin"}},
        archive, add_options);
    const auto add_progress = add_operation->latest_progress();
    AXIOM_CHECK(add_progress.has_value());
    AXIOM_CHECK(add_progress->reused_items == 1);
    AXIOM_CHECK(add_progress->reused_bytes == payload.size());
    axiom::test_archive(archive);

    const auto add_output = root / "add-output";
    axiom::extract_archive(archive, add_output, {});
    AXIOM_CHECK(read_all(add_output / "original.bin") == payload);
    AXIOM_CHECK(read_all(add_output / "copies" / "duplicate.bin") == payload);

    // The same data-range reuse must work when existing blocks are encrypted.
    const auto encrypted = root / "reuse-encrypted.axar";
    axiom::CompressionOptions encrypted_create;
    encrypted_create.password = "reuse password";
    axiom::create_archive({original}, encrypted, encrypted_create);
    auto encrypted_operation = std::make_shared<axiom::OperationControl>();
    axiom::CompressionOptions encrypted_add;
    encrypted_add.password = encrypted_create.password;
    encrypted_add.operation = encrypted_operation;
    axiom::add_to_archive(
        std::vector<axiom::ArchiveInput>{{duplicate, "copies/duplicate.bin"}},
        encrypted, encrypted_add);
    const auto encrypted_progress = encrypted_operation->latest_progress();
    AXIOM_CHECK(encrypted_progress.has_value());
    AXIOM_CHECK(encrypted_progress->reused_items == 1);
    AXIOM_CHECK(encrypted_progress->reused_bytes == payload.size());
    axiom::DecompressionOptions encrypted_test;
    encrypted_test.password = encrypted_create.password;
    axiom::test_archive(encrypted, encrypted_test);
    axiom::ExtractOptions encrypted_extract;
    encrypted_extract.password = encrypted_create.password;
    const auto encrypted_output = root / "encrypted-output";
    axiom::extract_archive(encrypted, encrypted_output, encrypted_extract);
    AXIOM_CHECK(read_all(encrypted_output / "copies" / "duplicate.bin") == payload);

    // Duplicate inputs in the same create pass should share their range
    // immediately; repack retains that identity-based coalescing.
    const auto repack_first = root / "repack-first.bin";
    const auto repack_second = root / "repack-second.bin";
    write_all(repack_first, payload);
    write_all(repack_second, payload);
    const auto repack_archive = root / "reuse-repack.axar";
    auto create_operation = std::make_shared<axiom::OperationControl>();
    axiom::CompressionOptions create_options;
    create_options.operation = create_operation;
    axiom::create_archive(
        {repack_first, repack_second}, repack_archive, create_options);
    const auto create_progress = create_operation->latest_progress();
    AXIOM_CHECK(create_progress.has_value());
    AXIOM_CHECK(create_progress->reused_items == 1);
    AXIOM_CHECK(create_progress->reused_bytes == payload.size());
    auto repack_operation = std::make_shared<axiom::OperationControl>();
    axiom::CompressionOptions repack_options;
    repack_options.operation = repack_operation;
    axiom::repack_archive(repack_archive, repack_options);
    const auto repack_progress = repack_operation->latest_progress();
    AXIOM_CHECK(repack_progress.has_value());
    AXIOM_CHECK(repack_progress->reused_items == 1);
    AXIOM_CHECK(repack_progress->reused_bytes == payload.size());
    axiom::test_archive(repack_archive);
    const auto repack_output = root / "repack-output";
    axiom::extract_archive(repack_archive, repack_output, {});
    AXIOM_CHECK(read_all(repack_output / "repack-first.bin") == payload);
    AXIOM_CHECK(read_all(repack_output / "repack-second.bin") == payload);

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_chunk_pipeline_and_read_plan() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);
    const auto make_payload = [](std::size_t size, std::uint32_t seed) {
        std::vector<std::uint8_t> bytes(size);
        std::uint32_t state = seed;
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            state = state * 1664525u + 1013904223u;
            // Compressible but content-defined: short runs of a varying byte.
            bytes[index] = static_cast<std::uint8_t>((state >> 29) + (index / 7));
        }
        return bytes;
    };
    const auto shared = make_payload(600u << 10, 0x5EED);
    const auto other = make_payload(300u << 10, 0xBEEF);
    for (int copy = 0; copy < 3; ++copy) {
        write_all(source / ("copy-" + std::to_string(copy) + ".bin"), shared);
    }
    write_all(source / "other.bin", other);

    axiom::CompressionOptions options;
    options.snapshot_min_chunk_size = 4u << 10;
    options.snapshot_average_chunk_size = 16u << 10;
    options.snapshot_max_chunk_size = 64u << 10;

    // Chunks compressed concurrently are written exactly where the serial
    // writer puts them.
    std::vector<std::uint8_t> reference_blocks;
    for (const std::size_t threads : {std::size_t{1}, std::size_t{4}, std::size_t{0}}) {
        options.thread_count = threads;
        const auto archive = root / ("snapshot-" + std::to_string(threads) + ".axar");
        axiom::create_snapshot_archive({source}, archive, "base", options);
        const auto blocks = axar_block_region(archive);
        if (reference_blocks.empty()) {
            reference_blocks = blocks;
        } else {
            AXIOM_CHECK(blocks == reference_blocks);
        }
    }

    // Three files share one set of chunks: extraction fetches each stored chunk
    // once rather than once per file, with and without read-ahead workers.
    const auto archive = root / "snapshot-4.axar";
    for (const std::size_t threads : {std::size_t{1}, std::size_t{4}}) {
        axiom::ExtractOptions extract;
        extract.thread_count = threads;
        extract.operation = std::make_shared<axiom::OperationControl>();
        const auto output = root / ("extract-" + std::to_string(threads));
        axiom::extract_archive(archive, output, extract);
        for (int copy = 0; copy < 3; ++copy) {
            AXIOM_CHECK(read_all(output / "source" / ("copy-" + std::to_string(copy) + ".bin")) ==
                        shared);
        }
        AXIOM_CHECK(read_all(output / "source" / "other.bin") == other);
        const auto progress = extract.operation->latest_progress();
        AXIOM_CHECK(progress.has_value());
        AXIOM_CHECK(progress->archive_bytes_read <= fs::file_size(archive));

        axiom::DecompressionOptions test;
        test.thread_count = threads;
        axiom::test_archive(archive, test);
    }

    // Skipping existing files jumps past reads that may already be in flight.
    // The remaining demand must use the same bounded worker queue.
    const auto skip_output = root / "skip-existing";
    fs::create_directories(skip_output / "source");
    const auto marker = bytes_from_string("leave this file untouched");
    for (int copy = 0; copy < 3; ++copy) {
        write_all(skip_output / "source" / ("copy-" + std::to_string(copy) + ".bin"), marker);
    }
    axiom::ExtractOptions skip;
    skip.thread_count = 4;
    skip.overwrite = axiom::ExtractOptions::Overwrite::skip;
    axiom::extract_archive(archive, skip_output, skip);
    for (int copy = 0; copy < 3; ++copy) {
        AXIOM_CHECK(read_all(skip_output / "source" / ("copy-" + std::to_string(copy) + ".bin")) == marker);
    }
    AXIOM_CHECK(read_all(skip_output / "source" / "other.bin") == other);

    // A chunk that only history references is still validated by test, while
    // restoring the current snapshot never reads it.
    const auto old_source = root / "old";
    const auto new_source = root / "new";
    fs::create_directories(old_source);
    fs::create_directories(new_source);
    write_all(old_source / "data.bin", make_payload(200u << 10, 0x01D));
    const auto current = make_payload(200u << 10, 0x0E3);
    write_all(new_source / "data.bin", current);
    options.thread_count = 4;
    const auto history = root / "history.axar";
    axiom::create_snapshot_archive({old_source}, history, "old", options);
    axiom::add_archive_snapshot({new_source}, history, "new", options);
    axiom::test_archive(history);
    auto corrupted = read_all(history);
    corrupted[64] ^= 0x5A;
    write_all(history, corrupted);
    expect_throws([&] { axiom::test_archive(history); });
    const auto restored = root / "restored";
    axiom::restore_archive_snapshot(history, "new", restored, {});
    AXIOM_CHECK(read_all(restored / "new" / "data.bin") == current);

    // Cancelling an appended snapshot while chunks are in flight rolls the
    // repository back to its previous generation.
    const auto before_size = fs::file_size(archive);
    auto cancel = std::make_shared<axiom::OperationControl>();
    cancel->set_progress_callback([&cancel](const axiom::OperationProgress& progress) {
        if (progress.completed_items >= 1) cancel->request_cancel();
    });
    auto cancelled_options = options;
    cancelled_options.operation = cancel;
    write_all(source / "copy-0.bin", make_payload(600u << 10, 0xC0FFEE));
    expect_throws([&] {
        axiom::add_archive_snapshot({source}, archive, "cancelled", cancelled_options);
    });
    AXIOM_CHECK(fs::file_size(archive) == before_size);
    AXIOM_CHECK(axiom::list_archive_snapshots(archive).size() == 1);
    axiom::test_archive(archive);

    // Same-size files are hashed before they are read. The ones that are not
    // duplicates are compressed from those verified bytes.
    const auto same_size = root / "same-size";
    fs::create_directories(same_size);
    write_all(same_size / "a.bin", make_payload(200u << 10, 11));
    write_all(same_size / "b.bin", make_payload(200u << 10, 12));
    write_all(same_size / "c.bin", make_payload(200u << 10, 11));
    write_all(same_size / "d.bin", make_payload(200u << 10, 13));
    axiom::CompressionOptions ordinary;
    ordinary.operation = std::make_shared<axiom::OperationControl>();
    const auto ordinary_archive = root / "same-size.axar";
    axiom::create_archive({same_size}, ordinary_archive, ordinary);
    const auto ordinary_progress = ordinary.operation->latest_progress();
    AXIOM_CHECK(ordinary_progress.has_value());
    AXIOM_CHECK(ordinary_progress->reused_bytes == (200u << 10));
    axiom::test_archive(ordinary_archive);
    const auto same_size_output = root / "same-size-output";
    axiom::extract_archive(ordinary_archive, same_size_output, {});
    for (const char* name : {"a.bin", "b.bin", "c.bin", "d.bin"}) {
        AXIOM_CHECK(read_all(same_size_output / "same-size" / name) ==
                    read_all(same_size / name));
    }

    // Selected extraction with an I/O buffer that does not align with the
    // subframes still delivers every byte in order.
    const auto seek_source = root / "seek";
    fs::create_directories(seek_source);
    const auto bulk = make_payload(3u << 20, 0x5EE4);
    write_all(seek_source / "bulk.bin", bulk);
    axiom::CompressionOptions seekable;
    seekable.block_size = 1u << 20;
    seekable.thread_count = 4;
    seekable.force_parallel_blocks = true;
    seekable.enable_file_filters = false;
    const auto seek_archive = root / "seek.axar";
    axiom::create_archive({seek_source}, seek_archive, seekable);
    axiom::ExtractOptions odd_buffer;
    odd_buffer.io_buffer_size = 100000;
    axiom::extract_entries(seek_archive, {"seek/bulk.bin"}, root / "seek-output", odd_buffer);
    AXIOM_CHECK(read_all(root / "seek-output" / "seek" / "bulk.bin") == bulk);

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_decoded_block_budget() {
    constexpr std::uint64_t limit = std::uint64_t{256} << 20;
    constexpr std::uint64_t block = std::uint64_t{64} << 20;
    std::uint64_t reserved = 0;
    for (unsigned job = 0; job < 4; ++job) {
        AXIOM_CHECK(axiom::detail::decoded_block_fits(limit, reserved, block));
        reserved += block;
    }
    // A reader that skips past these four in-flight jobs must wait for a
    // worker/reservation, not start a fifth decode on the calling thread.
    AXIOM_CHECK(!axiom::detail::decoded_block_fits(limit, reserved, block));
    reserved -= block;
    AXIOM_CHECK(axiom::detail::decoded_block_fits(limit, reserved, block));
    AXIOM_CHECK(axiom::detail::decoded_block_fits(limit, 0, limit * 2));
    AXIOM_CHECK(!axiom::detail::decoded_block_fits(limit, limit * 2, 1));
    AXIOM_CHECK(!axiom::detail::decoded_block_fits(
        limit, 1, std::numeric_limits<std::uint64_t>::max()));
}

void test_archive_snapshot_shared_executor() {
    const auto root = make_temp_dir();
    const auto input = root / "repeat.bin";
    const std::vector<std::uint8_t> data(5u << 20, 'A');
    write_all(input, data);
    axiom::CompressionOptions options;
    axiom::apply_compression_level(options, 9);
    options.thread_count = 2;
    options.snapshot_min_chunk_size = data.size();
    options.snapshot_average_chunk_size = data.size();
    options.snapshot_max_chunk_size = data.size();
    // This chunk produces both serial and parallel codec candidates. Its
    // tiny token streams do not otherwise pump the shared executor queue.
    const auto expected = axiom::compress(data, options);
    const auto archive = root / "snapshot.axar";
    // No wall-clock limit here: how long this takes depends on the build (a
    // sanitizer multiplies it by tens), and a deadlock is caught by the test
    // runner's own timeout, which is what a time bound in the test would only
    // imitate.
    axiom::create_snapshot_archive({input}, archive, "base", options);
    AXIOM_CHECK(axar_block_region(archive) == expected);
    axiom::test_archive(archive);

    // Cancellation after the serial parse must drain the queued parallel
    // candidate before its borrowed input goes out of scope.
    {
        auto cancel_options = options;
        auto operation = std::make_shared<axiom::OperationControl>();
        cancel_options.operation = operation;
        cancel_options.task_executor = std::make_shared<axiom::core::TaskExecutor>(1);
        cancel_options.compression_telemetry = [operation](const axiom::CompressionTelemetryEvent& event) {
            if (event.phase == axiom::CompressionTelemetryPhase::lz77_greedy) {
                operation->request_cancel();
            }
        };
        expect_throws([&] { (void)axiom::compress(data, cancel_options); });
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_large_profile_history_integrity() {
    const auto root = make_temp_dir();
    const auto input = root / "data.bin";
    const auto archive = root / "large.axar";
    std::vector<std::uint8_t> data(200u << 10);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>((i / 7 + i * 19) % 251);
    }
    write_all(input, data);
    axiom::CompressionOptions options;
    options.method = axiom::CompressionMethod::lzma2;
    options.block_size = std::size_t{8} << 30;
    options.auto_block_size_for_threads = false;
    options.thread_count = 2;
    options.enable_file_filters = false;
    axiom::create_archive({input}, archive, options);
    const auto old_payload = axar_block_region(archive);
    for (auto& byte : data) byte ^= 0x91;
    write_all(input, data);
    axiom::add_to_archive(std::vector<fs::path>{input}, archive, options);
    axiom::test_archive(archive);
    const auto intact = read_all(archive);
    auto damaged = intact;
    damaged[16 + old_payload.size() / 2] ^= 0x5a;
    write_all(archive, damaged);
    // The latest file remains readable, but Test must also check the retained
    // old block even when the archive has the large-solid feature flag.
    axiom::extract_archive(archive, root / "extracted", {});
    AXIOM_CHECK(read_all(root / "extracted" / "data.bin") == data);
    expect_throws([&] { axiom::test_archive(archive); });
    // Verify the AXC whole-block checksum, not only the per-frame decoder.
    damaged = intact;
    damaged[16 + 28] ^= 1;
    write_all(archive, damaged);
    expect_throws([&] { axiom::test_archive(archive); });
    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_gui_live_dedup_option_mapping() {
    axiom::gui::ArchiveFeatureOptions features;
    features.enable_content_dedup = true;
    features.dedup_min_chunk_size = 4u << 10;
    features.dedup_average_chunk_size = 8u << 10;
    features.dedup_max_chunk_size = 16u << 10;

    axiom::CompressionOptions options;
    axiom::gui::apply_content_dedup_options(features, false, options);
    AXIOM_CHECK(!options.enable_content_dedup);

    axiom::gui::apply_content_dedup_options(features, true, options);
    AXIOM_CHECK(options.enable_content_dedup);
    AXIOM_CHECK(options.snapshot_min_chunk_size == (4u << 10));
    AXIOM_CHECK(options.snapshot_average_chunk_size == (8u << 10));
    AXIOM_CHECK(options.snapshot_max_chunk_size == (16u << 10));

    features.enable_content_dedup = false;
    axiom::gui::apply_content_dedup_options(features, true, options);
    AXIOM_CHECK(!options.enable_content_dedup);
}

void test_archive_live_dedup() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);

    const auto make_payload = [](std::size_t size, std::uint32_t seed) {
        std::vector<std::uint8_t> bytes(size);
        std::uint32_t state = seed;
        for (auto& byte : bytes) {
            state = state * 1664525u + 1013904223u;
            byte = static_cast<std::uint8_t>(state >> 24);
        }
        return bytes;
    };
    const auto shared = make_payload(192u << 10, 0xD3D0A11u);
    const auto other = make_payload(96u << 10, 0x51ECA11u);
    write_all(source / "a.bin", shared);
    write_all(source / "b.bin", shared);
    write_all(source / "other.bin", other);

    axiom::CompressionOptions options;
    options.enable_content_dedup = true;
    options.thread_count = 1;
    options.snapshot_min_chunk_size = 4u << 10;
    options.snapshot_average_chunk_size = 8u << 10;
    options.snapshot_max_chunk_size = 16u << 10;
    options.operation = std::make_shared<axiom::OperationControl>();
    const auto archive = root / "live-dedup.axar";
    axiom::create_archive({source}, archive, options);

    AXIOM_CHECK(axiom::archive_is_deduplicated(archive));
    AXIOM_CHECK(!axiom::archive_is_snapshot_repository(archive));
    const auto* provider = axiom::archive_provider_for_path(archive);
    AXIOM_CHECK(provider != nullptr);
    AXIOM_CHECK(provider->capabilities(archive).deduplicated_archive);
    const auto created_progress = options.operation->latest_progress();
    AXIOM_CHECK(created_progress.has_value());
    AXIOM_CHECK(created_progress->reused_bytes >= shared.size());
    axiom::test_archive(archive);

    // History and live-mutation profiles are intentionally mutually exclusive.
    {
        auto malformed = read_all(archive);
        malformed[10] |= 0x20;
        const auto bad = root / "live-and-snapshot.axar";
        write_all(bad, malformed);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }

    const auto duplicate = root / "duplicate.bin";
    write_all(duplicate, shared);
    axiom::CompressionOptions add_options;
    add_options.operation = std::make_shared<axiom::OperationControl>();
    axiom::add_to_archive(
        std::vector<axiom::ArchiveInput>{{duplicate, "copies/a.bin"}},
        archive, add_options);
    const auto add_progress = add_options.operation->latest_progress();
    AXIOM_CHECK(add_progress.has_value());
    AXIOM_CHECK(add_progress->reused_bytes == shared.size());

    auto changed = shared;
    for (std::size_t index = 71u << 10; index < (75u << 10); ++index) {
        changed[index] ^= static_cast<std::uint8_t>(0x5Au + (index & 7u));
    }
    write_all(duplicate, changed);
    axiom::add_to_archive(
        std::vector<axiom::ArchiveInput>{{duplicate, "source/a.bin"}},
        archive, {});
    axiom::move_archive_entries(
        archive, {axiom::ArchiveMove{"copies/a.bin", "moved/a.bin"}}, {});
    axiom::delete_from_archive(archive, {"source/b.bin"}, {});

    axiom::test_archive(archive);

    const auto output = root / "output";
    axiom::extract_archive(archive, output, {});
    AXIOM_CHECK(read_all(output / "source" / "a.bin") == changed);
    AXIOM_CHECK(read_all(output / "source" / "other.bin") == other);
    AXIOM_CHECK(read_all(output / "moved" / "a.bin") == shared);
    AXIOM_CHECK(!fs::exists(output / "source" / "b.bin"));

    // A mapped sync keeps the archive in the same profile, adds new chunks,
    // and removes every live path outside the desired source tree.
    write_all(source / "a.bin", changed);
    fs::remove(source / "b.bin");
    fs::remove(source / "other.bin");
    const auto synced = make_payload(80u << 10, 0xA11CE55u);
    write_all(source / "new.bin", synced);
    axiom::sync_archive(
        std::vector<axiom::ArchiveInput>{{source, "source"}}, archive, {});
    const auto before_repack = fs::file_size(archive);
    axiom::repack_archive(archive, {});
    AXIOM_CHECK(fs::file_size(archive) <= before_repack);
    AXIOM_CHECK(axiom::archive_is_deduplicated(archive));
    axiom::test_archive(archive);
    const auto sync_output = root / "sync-output";
    axiom::extract_archive(archive, sync_output, {});
    AXIOM_CHECK(read_all(sync_output / "source" / "a.bin") == changed);
    AXIOM_CHECK(read_all(sync_output / "source" / "new.bin") == synced);
    AXIOM_CHECK(!fs::exists(sync_output / "moved"));
    AXIOM_CHECK(!fs::exists(sync_output / "source" / "other.bin"));

    const auto signing_key = axiom::generate_archive_signing_key();
    axiom::sign_archive(archive, signing_key);
    const auto signature = axiom::verify_archive_signature(
        archive, {}, signing_key.public_key);
    AXIOM_CHECK(signature.present && signature.valid && signature.trusted_key);
    axiom::add_to_archive(
        std::vector<axiom::ArchiveInput>{{duplicate, "post-sign.bin"}},
        archive, {});
    AXIOM_CHECK(!axiom::verify_archive_signature(archive).present);
    axiom::test_archive(archive);

    axiom::CompressionOptions encrypted = options;
    encrypted.operation.reset();
    encrypted.password = "live-dedup-password";
    encrypted.encrypt_header = true;
    encrypted.use_encryption_v2 = true;
    const auto encrypted_archive = root / "live-dedup-encrypted.axar";
    axiom::create_archive({source}, encrypted_archive, encrypted);
    axiom::CompressionOptions encrypted_add = encrypted;
    encrypted_add.enable_content_dedup = false;
    axiom::add_to_archive(
        std::vector<axiom::ArchiveInput>{{duplicate, "encrypted-copy.bin"}},
        encrypted_archive, encrypted_add);
    axiom::DecompressionOptions encrypted_read;
    encrypted_read.password = encrypted.password;
    axiom::test_archive(encrypted_archive, encrypted_read);
    axiom::repack_archive(encrypted_archive, encrypted_add);
    axiom::test_archive(encrypted_archive, encrypted_read);

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_snapshots() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);

    const auto make_payload = [](std::size_t size, std::uint8_t seed) {
        std::vector<std::uint8_t> bytes(size);
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            const auto block = static_cast<std::uint8_t>((index / 97) & 0xFFu);
            bytes[index] = static_cast<std::uint8_t>(seed + block +
                                                      ((index * 13) >> 8));
        }
        return bytes;
    };
    const auto base_a = make_payload(96u << 10, 0x21);
    const auto base_b = make_payload(72u << 10, 0x73);
    write_all(source / "a.bin", base_a);
    write_all(source / "b.bin", base_b);

    axiom::CompressionOptions options;
    options.thread_count = 1;
    options.block_size = 32u << 10;
    options.snapshot_min_chunk_size = 4u << 10;
    options.snapshot_average_chunk_size = 8u << 10;
    options.snapshot_max_chunk_size = 16u << 10;
    const auto ordinary_archive = root / "ordinary.axar";
    axiom::create_archive({source}, ordinary_archive, options);
    const auto ordinary_storage = axiom::analyze_archive_storage(ordinary_archive);
    AXIOM_CHECK(ordinary_storage.physical_layout_exact);
    AXIOM_CHECK(ordinary_storage.packed_sizes_complete);
    AXIOM_CHECK(!ordinary_storage.snapshot_repository);
    AXIOM_CHECK(!ordinary_storage.deduplicated);
    AXIOM_CHECK(ordinary_storage.logical_bytes == base_a.size() + base_b.size());
    AXIOM_CHECK(ordinary_storage.stored_payload_bytes +
                    ordinary_storage.unreferenced_payload_bytes +
                    ordinary_storage.metadata_and_service_bytes ==
                ordinary_storage.physical_bytes);
    const auto archive = root / "snapshots.axar";
    axiom::create_snapshot_archive({source}, archive, "base", options);
    AXIOM_CHECK(axiom::archive_is_snapshot_repository(archive));
    axiom::test_archive(archive);

    const auto first = axiom::list_archive_snapshots(archive);
    AXIOM_CHECK(first.size() == 1);
    AXIOM_CHECK(first.front().name == "base");
    AXIOM_CHECK(first.front().current);
    AXIOM_CHECK(first.front().file_bytes == base_a.size() + base_b.size());
    const auto initial_storage = axiom::analyze_archive_storage(archive);
    AXIOM_CHECK(initial_storage.snapshot_repository);
    AXIOM_CHECK(initial_storage.deduplicated);
    AXIOM_CHECK(initial_storage.snapshots.size() == 1);
    AXIOM_CHECK(initial_storage.logical_bytes == base_a.size() + base_b.size());
    AXIOM_CHECK(initial_storage.referenced_logical_bytes == initial_storage.logical_bytes);
    AXIOM_CHECK(initial_storage.unique_content_bytes > 0);
    AXIOM_CHECK(initial_storage.stored_payload_bytes > 0);
    AXIOM_CHECK(initial_storage.history_only_content_bytes == 0);
    AXIOM_CHECK(initial_storage.snapshots.front().added_entries == 3);
    AXIOM_CHECK(initial_storage.snapshots.front().modified_entries == 0);
    AXIOM_CHECK(initial_storage.snapshots.front().removed_entries == 0);
    AXIOM_CHECK(initial_storage.stored_payload_bytes +
                    initial_storage.unreferenced_payload_bytes +
                    initial_storage.metadata_and_service_bytes ==
                initial_storage.physical_bytes);
    AXIOM_CHECK(initial_storage.files.size() == 2);
    AXIOM_CHECK(initial_storage.files.front().logical_bytes >=
                initial_storage.files.back().logical_bytes);
    const auto live_entries = axiom::list_archive(archive);
    const auto live_file = std::find_if(
        live_entries.begin(), live_entries.end(),
        [](const axiom::ArchiveEntry& entry) { return entry.path == "source/a.bin"; });
    AXIOM_CHECK(live_file != live_entries.end());
    AXIOM_CHECK(live_file->chunk_count > 1);

    const auto base_restore = root / "base-restore";
    axiom::ExtractOptions restore_options;
    restore_options.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
    axiom::restore_archive_snapshot(archive, "base", base_restore, restore_options);
    AXIOM_CHECK(read_all(base_restore / "source" / "a.bin") == base_a);
    AXIOM_CHECK(read_all(base_restore / "source" / "b.bin") == base_b);

    auto changed_a = base_a;
    for (std::size_t index = 43u << 10; index < (47u << 10); ++index) {
        changed_a[index] ^= static_cast<std::uint8_t>(0x5Au + (index & 7u));
    }
    write_all(source / "a.bin", changed_a);
    const auto changed_b = base_b;
    axiom::add_archive_snapshot({source}, archive, "changed", options);
    axiom::test_archive(archive);

    const auto snapshots = axiom::list_archive_snapshots(archive);
    AXIOM_CHECK(snapshots.size() == 2);
    AXIOM_CHECK(snapshots.back().name == "changed");
    AXIOM_CHECK(snapshots.back().current);
    AXIOM_CHECK(!snapshots.front().current);
    const auto changes = axiom::diff_archive_snapshots(archive, "base", "changed");
    AXIOM_CHECK(std::any_of(
        changes.begin(), changes.end(), [](const axiom::ArchiveSnapshotChange& change) {
            return change.path == "source/a.bin" &&
                   change.kind == axiom::ArchiveSnapshotChangeKind::modified;
        }));
    const auto changed_storage = axiom::analyze_archive_storage(archive);
    AXIOM_CHECK(changed_storage.snapshots.size() == 2);
    AXIOM_CHECK(changed_storage.referenced_logical_bytes ==
                changed_storage.snapshots[0].snapshot.file_bytes +
                    changed_storage.snapshots[1].snapshot.file_bytes);
    AXIOM_CHECK(changed_storage.deduplication_saved_bytes > 0);
    AXIOM_CHECK(changed_storage.history_only_content_bytes > 0);
    AXIOM_CHECK(changed_storage.history_only_stored_bytes > 0);
    AXIOM_CHECK(changed_storage.snapshots[1].modified_entries >= 1);
    AXIOM_CHECK(changed_storage.snapshots[1].new_content_bytes <
                changed_storage.snapshots[1].unique_content_bytes);

    std::error_code metadata_stamp_error;
    const auto metadata_stamp = fs::last_write_time(
        source / "b.bin", metadata_stamp_error);
    AXIOM_CHECK(!metadata_stamp_error);
    fs::last_write_time(source / "b.bin", metadata_stamp + std::chrono::seconds(120),
                        metadata_stamp_error);
    AXIOM_CHECK(!metadata_stamp_error);
    axiom::add_archive_snapshot({source}, archive, "metadata", options);
    const auto metadata_changes =
        axiom::diff_archive_snapshots(archive, "changed", "metadata");
    AXIOM_CHECK(std::any_of(
        metadata_changes.begin(), metadata_changes.end(),
        [](const axiom::ArchiveSnapshotChange& change) {
            return change.path == "source/b.bin" &&
                   change.kind == axiom::ArchiveSnapshotChangeKind::modified;
        }));
    const auto metadata_storage = axiom::analyze_archive_storage(archive);
    AXIOM_CHECK(metadata_storage.snapshots.size() == 3);
    AXIOM_CHECK(metadata_storage.snapshots.back().modified_entries >= 1);
    AXIOM_CHECK(metadata_storage.snapshots.back().new_content_bytes == 0);
    AXIOM_CHECK(metadata_storage.snapshots.back().new_stored_bytes == 0);

    const auto changed_restore = root / "changed-restore";
    axiom::restore_archive_snapshot(archive, "changed", changed_restore, restore_options);
    AXIOM_CHECK(read_all(changed_restore / "source" / "a.bin") == changed_a);
    AXIOM_CHECK(read_all(changed_restore / "source" / "b.bin") == changed_b);
    expect_throws([&] { axiom::restore_archive_snapshot(archive, "missing", root / "nope", {}); });
    expect_throws([&] { axiom::prune_archive_snapshots(archive, {"metadata"}, {}); });
    expect_throws([&] { axiom::add_to_archive({source}, archive, {}); });

    axiom::prune_archive_snapshots(archive, {"base"}, options);
    AXIOM_CHECK(axiom::list_archive_snapshots(archive).size() == 2);
    axiom::repack_archive(archive, options);
    axiom::test_archive(archive);
    const auto repacked_storage = axiom::analyze_archive_storage(archive);
    AXIOM_CHECK(repacked_storage.unreferenced_payload_bytes == 0);
    AXIOM_CHECK(repacked_storage.stored_payload_bytes +
                    repacked_storage.metadata_and_service_bytes ==
                repacked_storage.physical_bytes);
    const auto post_repack_restore = root / "post-repack";
    axiom::restore_archive_snapshot(archive, "changed", post_repack_restore,
                                     restore_options);
    AXIOM_CHECK(read_all(post_repack_restore / "source" / "a.bin") == changed_a);

    axiom::CompressionOptions encrypted = options;
    encrypted.password = "snapshot-password";
    encrypted.encrypt_header = true;
    encrypted.use_encryption_v2 = true;
    const auto encrypted_archive = root / "encrypted-snapshots.axar";
    axiom::create_snapshot_archive({source}, encrypted_archive, "encrypted", encrypted);
    axiom::test_archive(encrypted_archive, axiom::DecompressionOptions{
        .password = encrypted.password});
    AXIOM_CHECK(axiom::list_archive_snapshots(encrypted_archive, encrypted.password).size() == 1);
    expect_throws([&] { (void)axiom::list_archive_snapshots(encrypted_archive, "wrong"); });
    AXIOM_CHECK(axiom::analyze_archive_storage(
                    encrypted_archive, encrypted.password).snapshots.size() == 1);
    expect_throws([&] {
        (void)axiom::analyze_archive_storage(encrypted_archive, "wrong");
    });
    axiom::repack_archive(encrypted_archive, encrypted);
    axiom::test_archive(encrypted_archive, axiom::DecompressionOptions{
        .password = encrypted.password});

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_file_manager_apis() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src / "folder");
    write_all(src / "keep.txt", bytes_from_string("keep"));
    write_all(src / "folder" / "existing.txt", bytes_from_string("existing"));

    const auto archive = root / "drag.axar";
    axiom::create_archive({src}, archive, {});
    AXIOM_CHECK(axiom::archive_encryption_mode(archive) ==
                axiom::ArchiveEncryptionMode::none);

    const auto dropped = root / "dropped.txt";
    const auto dropped_bytes = bytes_from_string("dropped into an archive folder");
    write_all(dropped, dropped_bytes);
    const auto tree = root / "tree";
    fs::create_directories(tree / "deep");
    write_all(tree / "deep" / "leaf.txt", bytes_from_string("leaf"));

    const std::vector<axiom::ArchiveInput> mapped = {
        {dropped, "src/folder/dropped.txt"},
        {tree, "src/folder/tree"},
        {dropped, "virtual/deep/lone.txt"},
    };
    axiom::add_to_archive(mapped, archive, {});
    axiom::test_archive(archive);

    // Invalid, duplicate, and type-changing destinations fail without modifying
    // the existing archive.
    const auto before_invalid = read_all(archive);
    expect_throws([&] {
        axiom::add_to_archive(
            std::vector<axiom::ArchiveInput>{{dropped, "../escape.txt"}}, archive, {});
    });
    expect_throws([&] {
        axiom::add_to_archive(
            std::vector<axiom::ArchiveInput>{{dropped, "src/folder/x.txt"},
                                             {dropped, "src/folder/x.txt"}},
            archive, {});
    });
    expect_throws([&] {
        axiom::add_to_archive(
            std::vector<axiom::ArchiveInput>{{dropped, "src/folder"}}, archive, {});
    });
    AXIOM_CHECK(read_all(archive) == before_invalid);

    // Single-file extraction does not spill unrelated archive entries.
    const auto one = root / "one";
    axiom::extract_entries(archive, {"src/folder/dropped.txt"}, one, {});
    AXIOM_CHECK(read_all(one / "src" / "folder" / "dropped.txt") == dropped_bytes);
    AXIOM_CHECK(!fs::exists(one / "src" / "keep.txt"));
    AXIOM_CHECK(!fs::exists(one / "src" / "folder" / "existing.txt"));

    // Directory selection includes its subtree and overlapping selections are
    // naturally deduplicated.
    const auto subtree = root / "subtree";
    axiom::extract_entries(
        archive, {"src/folder/tree", "src/folder/tree/deep/leaf.txt"}, subtree, {});
    AXIOM_CHECK(read_all(subtree / "src" / "folder" / "tree" / "deep" / "leaf.txt") ==
                bytes_from_string("leaf"));
    AXIOM_CHECK(!fs::exists(subtree / "src" / "keep.txt"));
    const auto implicit = root / "implicit";
    axiom::extract_entries(archive, {"virtual"}, implicit, {});
    AXIOM_CHECK(read_all(implicit / "virtual" / "deep" / "lone.txt") == dropped_bytes);
    expect_throws([&] {
        axiom::extract_entries(archive, {"src/missing.txt"}, root / "missing", {});
    });

    // Moves rewrite only paths/directory metadata; content remains intact.
    axiom::move_archive_entries(
        archive,
        {{"src/folder/dropped.txt", "src/folder/renamed.txt"},
         {"src/folder/tree", "src/moved"}},
        {});
    axiom::move_archive_entries(archive, {{"virtual", "src/implicit"}}, {});
    axiom::test_archive(archive);
    const auto moved = root / "moved-out";
    axiom::extract_entries(archive, {"src/folder/renamed.txt", "src/moved"}, moved, {});
    AXIOM_CHECK(read_all(moved / "src" / "folder" / "renamed.txt") == dropped_bytes);
    AXIOM_CHECK(read_all(moved / "src" / "moved" / "deep" / "leaf.txt") ==
                bytes_from_string("leaf"));
    const auto implicit_moved = root / "implicit-moved";
    axiom::extract_entries(archive, {"src/implicit"}, implicit_moved, {});
    AXIOM_CHECK(read_all(implicit_moved / "src" / "implicit" / "deep" / "lone.txt") ==
                dropped_bytes);

    const auto before_collision = read_all(archive);
    expect_throws([&] {
        axiom::move_archive_entries(archive, {{"src", "src/folder/inside"}}, {});
    });
    expect_throws([&] {
        axiom::move_archive_entries(
            archive, {{"src/folder/renamed.txt", "src/folder/existing.txt"}}, {});
    });
    AXIOM_CHECK(read_all(archive) == before_collision);

    auto cancelled = std::make_shared<axiom::OperationControl>();
    cancelled->request_cancel();
    axiom::CompressionOptions cancelled_options;
    cancelled_options.operation = cancelled;
    expect_throws([&] {
        axiom::add_to_archive(
            std::vector<axiom::ArchiveInput>{{dropped, "src/cancelled.txt"}},
            archive, cancelled_options);
    });
    AXIOM_CHECK(read_all(archive) == before_collision);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// delete removes entries (and directory subtrees) and reclaims their space; repack
// reclaims dead space left behind by a replace.
void test_archive_delete_repack() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src / "keep");
    const auto big = bytes_from_string(std::string(50000, 'Z'));
    write_all(src / "big.bin", big);
    write_all(src / "keep" / "small.txt", bytes_from_string("keep me"));

    axiom::CompressionOptions opt;
    opt.block_size = 8 * 1024;  // several blocks, so removal visibly shrinks the file
    const auto archive = root / "a.axar";
    axiom::create_archive({src}, archive, opt);
    const auto size_full = fs::file_size(archive);

    // Delete the big file: it disappears and the archive shrinks (space reclaimed).
    axiom::delete_from_archive(archive, {"src/big.bin"}, opt);
    axiom::test_archive(archive);
    {
        bool has_big = false, has_small = false;
        for (const auto& e : axiom::list_archive(archive)) {
            has_big = has_big || e.path == "src/big.bin";
            has_small = has_small || e.path == "src/keep/small.txt";
        }
        AXIOM_CHECK(!has_big);
        AXIOM_CHECK(has_small);
    }
    AXIOM_CHECK(fs::file_size(archive) < size_full);

    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});
    AXIOM_CHECK(read_all(dest / "src" / "keep" / "small.txt") == bytes_from_string("keep me"));
    AXIOM_CHECK(!fs::exists(dest / "src" / "big.bin"));

    // Deleting a directory removes its whole subtree.
    axiom::delete_from_archive(archive, {"src/keep"}, opt);
    for (const auto& e : axiom::list_archive(archive)) {
        AXIOM_CHECK(e.path != "src/keep" && e.path != "src/keep/small.txt");
    }

    // Repack reclaims the dead space a same-path replace leaves behind.
    const auto arch2 = root / "b.axar";
    write_all(src / "big.bin", big);
    axiom::create_archive({src}, arch2, opt);
    write_all(src / "big.bin", bytes_from_string(std::string(50000, 'Q')));
    axiom::add_to_archive({src}, arch2, opt);  // replaces big.bin; old blocks linger
    const auto bloated = fs::file_size(arch2);
    axiom::repack_archive(arch2, opt);
    axiom::test_archive(arch2);
    AXIOM_CHECK(fs::file_size(arch2) < bloated);

    const auto dest2 = root / "out2";
    axiom::extract_archive(arch2, dest2, {});
    AXIOM_CHECK(read_all(dest2 / "src" / "big.bin") == bytes_from_string(std::string(50000, 'Q')));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// update adds new + replaces newer (by mtime); fresh refreshes only existing files;
// sync mirrors the inputs, deleting archived entries no longer on disk.
void test_archive_update_sync() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "a.txt", bytes_from_string("A original"));

    const auto archive = root / "a.axar";
    axiom::create_archive({src}, archive, {});

    auto has = [&](const std::string& path) {
        for (const auto& e : axiom::list_archive(archive)) {
            if (e.path == path) return true;
        }
        return false;
    };

    // update: a brand-new file is added; the unchanged a.txt is left alone.
    write_all(src / "b.txt", bytes_from_string("B new"));
    axiom::update_archive({src}, archive, {}, /*fresh_only=*/false);
    AXIOM_CHECK(has("src/a.txt") && has("src/b.txt"));

    // A newer a.txt (bumped mtime) is replaced by update.
    write_all(src / "a.txt", bytes_from_string("A UPDATED, different length"));
    std::error_code ec;
    const auto stamp = fs::last_write_time(src / "a.txt", ec);
    fs::last_write_time(src / "a.txt", stamp + std::chrono::seconds(120), ec);
    axiom::update_archive({src}, archive, {}, /*fresh_only=*/false);
    {
        const auto dest = root / "out";
        axiom::extract_archive(archive, dest, {});
        AXIOM_CHECK(read_all(dest / "src" / "a.txt") == bytes_from_string("A UPDATED, different length"));
        AXIOM_CHECK(read_all(dest / "src" / "b.txt") == bytes_from_string("B new"));
    }

    // fresh: a new file is NOT added (fresh only refreshes files already present).
    write_all(src / "c.txt", bytes_from_string("C not added by fresh"));
    axiom::update_archive({src}, archive, {}, /*fresh_only=*/true);
    AXIOM_CHECK(!has("src/c.txt"));

    // sync: c.txt (now on disk) is added; b.txt (removed from disk) is deleted.
    fs::remove(src / "b.txt", ec);
    axiom::sync_archive({src}, archive, {});
    axiom::test_archive(archive);
    AXIOM_CHECK(has("src/c.txt"));
    AXIOM_CHECK(!has("src/b.txt"));

    // A file chosen directly in the GUI must retain its full existing archive
    // path instead of being added again at the archive root.
    write_all(src / "a.txt", bytes_from_string("A MAPPED UPDATE"));
    const auto mapped_stamp = fs::last_write_time(src / "a.txt", ec);
    fs::last_write_time(src / "a.txt", mapped_stamp + std::chrono::seconds(240), ec);
    axiom::update_archive(
        std::vector<axiom::ArchiveInput>{{src / "a.txt", "src/a.txt"}},
        archive, {}, /*fresh_only=*/false);
    AXIOM_CHECK(!has("a.txt"));
    {
        const auto dest = root / "mapped-file-out";
        axiom::extract_archive(archive, dest, {});
        AXIOM_CHECK(read_all(dest / "src" / "a.txt") ==
                    bytes_from_string("A MAPPED UPDATE"));
    }

    // A folder selected as "contents at archive root" can be synchronized
    // without inventing an extra parent directory.
    const auto loose = root / "loose";
    fs::create_directories(loose);
    write_all(loose / "one.txt", bytes_from_string("one"));
    write_all(loose / "two.txt", bytes_from_string("two"));
    const auto root_archive = root / "root-content.axar";
    axiom::create_archive({loose / "one.txt", loose / "two.txt"}, root_archive, {});
    fs::remove(loose / "two.txt", ec);
    write_all(loose / "three.txt", bytes_from_string("three"));
    axiom::sync_archive(
        std::vector<axiom::ArchiveInput>{
            {loose / "one.txt", "one.txt"},
            {loose / "three.txt", "three.txt"}},
        root_archive, {});
    const auto root_entries = axiom::list_archive(root_archive);
    AXIOM_CHECK(std::any_of(root_entries.begin(), root_entries.end(),
                            [](const auto& entry) { return entry.path == "one.txt"; }));
    AXIOM_CHECK(std::any_of(root_entries.begin(), root_entries.end(),
                            [](const auto& entry) { return entry.path == "three.txt"; }));
    AXIOM_CHECK(std::none_of(root_entries.begin(), root_entries.end(),
                             [](const auto& entry) { return entry.path == "two.txt"; }));

    // The writable ZIP provider exposes the same mapped update/sync contract
    // used by the GUI.
    write_all(loose / "two.txt", bytes_from_string("two"));
    const auto root_zip = root / "root-content.zip";
    const auto* zip_provider = axiom::archive_provider_for_path(root_zip);
    AXIOM_CHECK(zip_provider != nullptr);
    zip_provider->create({loose / "one.txt", loose / "two.txt"}, root_zip, {});
    fs::remove(loose / "two.txt", ec);
    zip_provider->sync_mapped(
        std::vector<axiom::ArchiveInput>{
            {loose / "one.txt", "one.txt"},
            {loose / "three.txt", "three.txt"}},
        root_zip, {});
    const auto zip_entries = zip_provider->list(root_zip);
    AXIOM_CHECK(std::any_of(zip_entries.begin(), zip_entries.end(),
                            [](const auto& entry) { return entry.path == "one.txt"; }));
    AXIOM_CHECK(std::any_of(zip_entries.begin(), zip_entries.end(),
                            [](const auto& entry) { return entry.path == "three.txt"; }));
    AXIOM_CHECK(std::none_of(zip_entries.begin(), zip_entries.end(),
                             [](const auto& entry) { return entry.path == "two.txt"; }));

    fs::remove_all(root, ec);
}

void test_archive_single_pass_sync_transaction() {
    const auto root = make_temp_dir();
    const auto source = root / "transaction-source";
    fs::create_directories(source);
    write_all(source / "keep.txt", bytes_from_string("keep version one"));
    write_all(source / "remove.txt", bytes_from_string("remove me"));

    const auto archive = root / "transaction.axar";
    axiom::CompressionOptions create_options;
    create_options.recovery_percent = 10;
    axiom::create_archive({source}, archive, create_options);

    write_all(source / "keep.txt", bytes_from_string("keep version two"));
    std::error_code ec;
    const auto stamp = fs::last_write_time(source / "keep.txt", ec);
    fs::last_write_time(
        source / "keep.txt", stamp + std::chrono::seconds(240), ec);
    fs::remove(source / "remove.txt", ec);
    write_all(source / "added.txt", bytes_from_string("new payload"));

    auto operation = std::make_shared<axiom::OperationControl>();
    std::mutex progress_mutex;
    axiom::OperationStage previous_stage = axiom::OperationStage::scanning;
    unsigned recovery_transitions = 0;
    bool saw_comparing = false;
    bool saw_copying = false;
    bool saw_commit = false;
    bool saw_overall_phases = false;
    bool saw_sync_plan = false;
    operation->set_progress_callback([&](const axiom::OperationProgress& progress) {
        std::lock_guard lock(progress_mutex);
        if (progress.stage == axiom::OperationStage::recovering &&
            previous_stage != axiom::OperationStage::recovering) {
            ++recovery_transitions;
        }
        previous_stage = progress.stage;
        saw_comparing = saw_comparing ||
            progress.stage == axiom::OperationStage::comparing;
        saw_copying = saw_copying ||
            progress.stage == axiom::OperationStage::copying;
        saw_commit = saw_commit ||
            progress.stage == axiom::OperationStage::committing;
        saw_overall_phases = saw_overall_phases ||
            (progress.phase_count == 6 && progress.phase_index < 6);
        saw_sync_plan = saw_sync_plan ||
            (progress.planned_added_items == 1 &&
             progress.planned_updated_items == 1 &&
             progress.planned_removed_items == 1 &&
             progress.planned_unchanged_items >= 1);
    });

    auto options = create_options;
    options.operation = operation;
    const auto key = axiom::generate_archive_signing_key();
    axiom::ArchiveSyncFinalization finalization;
    finalization.comment = "single transaction";
    finalization.lock_archive = true;
    finalization.signing_key = &key;
    axiom::sync_archive({source}, archive, options, finalization);

    const auto entries = axiom::list_archive(archive);
    const auto has = [&](std::string_view path) {
        return std::any_of(entries.begin(), entries.end(), [path](const auto& entry) {
            return entry.path == path;
        });
    };
    AXIOM_CHECK(has("transaction-source/keep.txt"));
    AXIOM_CHECK(has("transaction-source/added.txt"));
    AXIOM_CHECK(!has("transaction-source/remove.txt"));
    AXIOM_CHECK(axiom::archive_comment(archive) == "single transaction");
    AXIOM_CHECK(axiom::archive_is_locked(archive));
    const auto signature = axiom::verify_archive_signature(archive);
    AXIOM_CHECK(signature.present && signature.valid);
    AXIOM_CHECK(axiom::archive_recovery_info(archive).present);
    axiom::test_archive(archive);

    {
        std::lock_guard lock(progress_mutex);
        AXIOM_CHECK(recovery_transitions == 1);
        AXIOM_CHECK(saw_comparing);
        AXIOM_CHECK(saw_copying);
        AXIOM_CHECK(saw_commit);
        AXIOM_CHECK(saw_overall_phases);
        AXIOM_CHECK(saw_sync_plan);
    }
    fs::remove_all(root, ec);
}

// Archive comment survives edits; lock makes every edit operation refuse while
// reads keep working.
void test_archive_comment_lock() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "a.txt", bytes_from_string("payload"));
    const auto archive = root / "a.axar";
    axiom::create_archive({src}, archive, {});

    AXIOM_CHECK(axiom::archive_comment(archive).empty());
    AXIOM_CHECK(!axiom::archive_is_locked(archive));

    const std::string note = "release build \xE2\x9C\x93 keep me";  // includes a UTF-8 check mark
    axiom::set_archive_comment(archive, note);
    AXIOM_CHECK(axiom::archive_comment(archive) == note);
    // Opening for browsing or listing carries the comment from the same read.
    if (const auto* provider = axiom::archive_provider_for_path(archive)) {
        AXIOM_CHECK(provider->open(archive).comment == note);
    } else {
        AXIOM_CHECK(false);
    }

    // The comment survives a later edit.
    write_all(src / "b.txt", bytes_from_string("more"));
    axiom::add_to_archive({src}, archive, {});
    AXIOM_CHECK(axiom::archive_comment(archive) == note);
    axiom::test_archive(archive);

    // Locking makes edits refuse; reads still succeed.
    axiom::lock_archive(archive);
    AXIOM_CHECK(axiom::archive_is_locked(archive));
    AXIOM_CHECK(axiom::archive_comment(archive) == note);
    axiom::test_archive(archive);
    AXIOM_CHECK(axiom::list_archive(archive).size() >= 2);
    expect_throws([&] { axiom::add_to_archive({src}, archive, {}); });
    expect_throws([&] { axiom::delete_from_archive(archive, {"src/a.txt"}, {}); });
    expect_throws([&] { axiom::repack_archive(archive, {}); });
    expect_throws([&] {
        axiom::move_archive_entries(archive, {{"src/a.txt", "src/moved.txt"}}, {});
    });
    expect_throws([&] { axiom::set_archive_comment(archive, "nope"); });
    expect_throws([&] { axiom::lock_archive(archive); });

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_recovery_and_volumes() {
    const auto root = make_temp_dir();
    const auto source = root / "payload.bin";
    std::vector<std::uint8_t> payload(48 * 1024);
    std::mt19937 random(0xA4104u);
    std::generate(payload.begin(), payload.end(), [&] {
        return static_cast<std::uint8_t>(random() & 0xFFu);
    });
    write_all(source, payload);

    axiom::CompressionOptions options;
    options.recovery_percent = 25;
    const auto archive = root / "resilient.axar";
    axiom::create_archive({source}, archive, options);
    auto recovery = axiom::archive_recovery_info(archive);
    AXIOM_CHECK(recovery.present);
    AXIOM_CHECK(recovery.percent == 25);
    AXIOM_CHECK(recovery.parity_shards >= 1);

    // Corrupt protected archive data while leaving the recovery locator intact.
    auto damaged = read_all(archive);
    AXIOM_CHECK(damaged.size() > 64);
    damaged[32] ^= 0xA5u;
    write_all(archive, damaged);
    expect_throws([&] { axiom::test_archive(archive); });
    AXIOM_CHECK(axiom::repair_archive(archive));
    axiom::test_archive(archive);
    {
        const auto extracted = root / "repaired";
        axiom::extract_archive(archive, extracted);
        AXIOM_CHECK(read_all(extracted / "payload.bin") == payload);
    }

    // Ordinary edits preserve an existing recovery percentage unless explicitly
    // replaced or removed.
    const auto added = root / "added.txt";
    write_all(added, bytes_from_string("added after recovery repair"));
    axiom::add_to_archive({added}, archive);
    recovery = axiom::archive_recovery_info(archive);
    AXIOM_CHECK(recovery.present && recovery.percent == 25);
    axiom::set_archive_comment(archive, "recovery survives directory rewrites");
    recovery = axiom::archive_recovery_info(archive);
    AXIOM_CHECK(recovery.present && recovery.percent == 25);
    axiom::test_archive(archive);

    // Two recovery volumes can replace one missing data volume and one data
    // volume whose payload checksum no longer matches its header.
    const auto volume_info = axiom::create_archive_volumes(archive, 4096, 2);
    AXIOM_CHECK(volume_info.data_volumes >= 3);
    AXIOM_CHECK(volume_info.recovery_volumes == 2);
    const auto part1 = root / "resilient.part001.axar";
    const auto part2 = root / "resilient.part002.axar";
    const auto part3 = root / "resilient.part003.axar";
    AXIOM_CHECK(axiom::archive_volume_set_info(part1).data_volumes ==
                volume_info.data_volumes);
    AXIOM_CHECK(axiom::is_axiom_archive_volume(part1));
    AXIOM_CHECK(axiom::archive_volume_data_set_complete(part1));
    AXIOM_CHECK(axiom::archive_volume_primary_path(root / "resilient.rev001") == part1);

    // A complete set is a directly readable, read-only archive. Remove the
    // original to prove list/test/extract do not fall back to or materialize it.
    const auto original_archive_bytes = read_all(archive);
    std::error_code error;
    AXIOM_CHECK(fs::remove(archive, error));
    const auto* volume_provider = axiom::archive_provider_for_contents(part1);
    AXIOM_CHECK(volume_provider != nullptr);
    const auto capabilities = volume_provider->capabilities(part1);
    AXIOM_CHECK(capabilities.list && capabilities.test && capabilities.extract);
    AXIOM_CHECK(capabilities.is_multi_volume);
    AXIOM_CHECK(!capabilities.create && !capabilities.update &&
                !capabilities.delete_entries && !capabilities.move_entries &&
                !capabilities.comments && !capabilities.lock &&
                !capabilities.can_create_volumes);
    const auto direct_entries = volume_provider->list(part1);
    AXIOM_CHECK(direct_entries.size() >= 2);
    volume_provider->test(part1);
    const auto direct_output = root / "direct-volume-output";
    volume_provider->extract_all(part1, direct_output);
    AXIOM_CHECK(read_all(direct_output / "payload.bin") == payload);
    AXIOM_CHECK(read_all(direct_output / "added.txt") ==
                bytes_from_string("added after recovery repair"));
    AXIOM_CHECK(!fs::exists(root / "resilient.axar"));
    expect_throws([&] { axiom::set_archive_comment(part1, "read only"); });

    AXIOM_CHECK(fs::remove(part2, error));
    AXIOM_CHECK(!axiom::archive_volume_data_set_complete(part1));
    expect_throws([&] { (void)axiom::list_archive(part1); });
    auto corrupt_volume = read_all(part1);
    AXIOM_CHECK(corrupt_volume.size() > 80);
    corrupt_volume[80] ^= 0x3Cu;
    write_all(part1, corrupt_volume);

    const auto joined = root / "joined.axar";
    axiom::join_archive_volumes(part3, joined);
    AXIOM_CHECK(read_all(joined) == original_archive_bytes);
    axiom::test_archive(joined);

    axiom::set_archive_recovery(joined, 0);
    AXIOM_CHECK(!axiom::archive_recovery_info(joined).present);
    axiom::test_archive(joined);

    fs::remove_all(root, error);
}

void test_archive_authenticity_and_sfx() {
    const auto root = make_temp_dir();
    const auto source = root / "signed.txt";
    const auto archive = root / "signed.axar";
    write_all(source, bytes_from_string("signed archive payload"));
    axiom::create_archive({source}, archive, {});

    AXIOM_CHECK(!axiom::verify_archive_signature(archive).present);
    const auto key = axiom::generate_archive_signing_key();
    axiom::sign_archive(archive, key);
    const auto verified = axiom::verify_archive_signature(archive, {}, key.public_key);
    AXIOM_CHECK(verified.present);
    AXIOM_CHECK(verified.valid);
    AXIOM_CHECK(verified.trusted_key);
    axiom::test_archive(archive);

    auto tampered = read_all(archive);
    AXIOM_CHECK(tampered.size() > 20);
    tampered[16] ^= 0x40u;
    const auto bad = root / "tampered.axar";
    write_all(bad, tampered);
    const auto rejected = axiom::verify_archive_signature(bad);
    AXIOM_CHECK(rejected.present);
    AXIOM_CHECK(!rejected.valid);
    expect_throws([&] { axiom::test_archive(bad); });

    // Any archive edit deliberately removes the stale signature.
    axiom::set_archive_comment(archive, "changed after signing");
    AXIOM_CHECK(!axiom::verify_archive_signature(archive).present);

    // SFX packaging preserves the PE image and the exact archive, separated by
    // the v2 descriptor written at the end of the image.
    const auto stub = root / "stub.exe";
    const auto sfx = root / "package.exe";
    const auto stub_bytes = synthetic_pe_stub();
    write_all(stub, stub_bytes);
    const auto archive_bytes = read_all(archive);
    axiom::create_sfx_archive(archive, stub, sfx);
    const auto packaged = read_all(sfx);
    AXIOM_CHECK(packaged.size() ==
                stub_bytes.size() + axiom::kSfxDescriptorSize + archive_bytes.size());
    AXIOM_CHECK(std::equal(stub_bytes.begin(), stub_bytes.end(), packaged.begin()));
    AXIOM_CHECK(std::equal(kSfxDescriptorMagicBytes.begin(),
                           kSfxDescriptorMagicBytes.end(),
                           packaged.begin() +
                               static_cast<std::ptrdiff_t>(stub_bytes.size())));
    AXIOM_CHECK(std::equal(
        archive_bytes.begin(), archive_bytes.end(),
        packaged.begin() + static_cast<std::ptrdiff_t>(
                               stub_bytes.size() + axiom::kSfxDescriptorSize)));

    // The descriptor resolves to the payload, and its recorded hash prefix
    // matches the archive actually embedded.
    {
        const auto located = axiom::sfx_locate_payload(sfx);
        AXIOM_CHECK(located.has_value());
        AXIOM_CHECK(located->format == axiom::SfxFormat::v2);
        AXIOM_CHECK(located->payload_offset ==
                    stub_bytes.size() + axiom::kSfxDescriptorSize);
        AXIOM_CHECK(located->payload_size == archive_bytes.size());
        const auto digest = axiom::core::Blake3::hash(
            std::span<const std::uint8_t>(archive_bytes));
        AXIOM_CHECK(std::equal(located->payload_hash.begin(),
                               located->payload_hash.end(), digest.begin()));
    }

    // A descriptor with a valid CRC is still rejected when its structural
    // contract is not exact. The CRC only protects the fields; it does not
    // make an impossible layout meaningful.
    for (const auto mutate : {0, 1, 2}) {
        auto malformed = packaged;
        const std::size_t descriptor = stub_bytes.size();
        if (mutate == 0) store_le(malformed, descriptor + 10, 63, 2);
        if (mutate == 1) store_le(malformed, descriptor + 12, 1, 4);
        if (mutate == 2) store_le(malformed, descriptor + 56, 1, 4);
        refresh_sfx_descriptor_crc(malformed, descriptor);
        const auto path = root / ("malformed-descriptor-" + std::to_string(mutate) + ".exe");
        write_all(path, malformed);
        AXIOM_CHECK(!axiom::sfx_locate_payload(path).has_value());
    }

    // The whole point of anchoring on the PE image: appending an Authenticode
    // certificate must not displace the payload. The v1 trailer, read from
    // EOF-16, could never survive this, which is why the layout changed.
    {
        const auto signed_sfx = root / "package-signed.exe";
        write_all(signed_sfx, with_appended_certificate(packaged));
        const auto located = axiom::sfx_locate_payload(signed_sfx);
        AXIOM_CHECK(located.has_value());
        AXIOM_CHECK(located->format == axiom::SfxFormat::v2);
        AXIOM_CHECK(located->payload_offset ==
                    stub_bytes.size() + axiom::kSfxDescriptorSize);
        AXIOM_CHECK(located->payload_size == archive_bytes.size());
        AXIOM_CHECK(axiom::is_axiom_sfx_archive(signed_sfx));
        // Still a fully readable archive through the SFX wrapper.
        const auto listed = axiom::list_archive(signed_sfx);
        AXIOM_CHECK(!listed.empty());
    }

    // Executables produced before 0.8.0.0 carry the v1 trailer and must keep
    // working, so the reader falls back when no descriptor is present.
    {
        const auto legacy = root / "legacy.exe";
        auto legacy_bytes = stub_bytes;
        legacy_bytes.insert(legacy_bytes.end(), archive_bytes.begin(),
                            archive_bytes.end());
        const std::string legacy_magic = "AXIOMSFX";
        legacy_bytes.insert(legacy_bytes.end(), legacy_magic.begin(),
                            legacy_magic.end());
        for (unsigned index = 0; index < 8; ++index) {
            legacy_bytes.push_back(static_cast<std::uint8_t>(
                (archive_bytes.size() >> (index * 8)) & 0xFF));
        }
        write_all(legacy, legacy_bytes);
        const auto located = axiom::sfx_locate_payload(legacy);
        AXIOM_CHECK(located.has_value());
        AXIOM_CHECK(located->format == axiom::SfxFormat::legacy);
        AXIOM_CHECK(located->payload_offset == stub_bytes.size());
        AXIOM_CHECK(located->payload_size == archive_bytes.size());
        AXIOM_CHECK(!axiom::list_archive(legacy).empty());
    }

    // Product builds package the PE image directly from an embedded resource,
    // without installing or materializing a separate stub executable.
    const auto embedded_sfx = root / "embedded-package.exe";
    axiom::create_sfx_archive(
        archive, std::span<const std::uint8_t>(stub_bytes), embedded_sfx);
    AXIOM_CHECK(read_all(embedded_sfx) == packaged);
    expect_throws([&] {
        axiom::create_sfx_archive(
            archive, std::span<const std::uint8_t>{},
            root / "empty-stub.exe");
    });
    // A stub that is not a PE image has no computable descriptor position.
    expect_throws([&] {
        const auto garbage = bytes_from_string("MZ fake test stub");
        axiom::create_sfx_archive(
            archive, std::span<const std::uint8_t>(garbage),
            root / "garbage-stub.exe");
    });
    // Signing belongs on the finished executable; packaging onto an already
    // signed stub would silently invalidate that signature.
    expect_throws([&] {
        const auto signed_stub = with_appended_certificate(stub_bytes);
        axiom::create_sfx_archive(
            archive, std::span<const std::uint8_t>(signed_stub),
            root / "signed-stub.exe");
    });
    expect_throws([&] {
        auto overlay_stub = stub_bytes;
        overlay_stub.push_back(0xA5);
        axiom::create_sfx_archive(
            archive, std::span<const std::uint8_t>(overlay_stub),
            root / "overlay-stub.exe");
    });
    expect_throws([&] {
        axiom::create_sfx_archive(archive, stub, stub);
    });
    expect_throws([&] {
        const auto empty_archive = root / "empty.axar";
        write_all(empty_archive, {});
        axiom::create_sfx_archive(
            empty_archive, std::span<const std::uint8_t>(stub_bytes),
            root / "empty-archive.exe");
    });

    std::error_code error;
    fs::remove_all(root, error);
}

// The self-extractor's command line, configuration blob, and authoring format.
// These parse input that arrives with an untrusted executable, so the negative
// cases matter as much as the positive ones.
void test_sfx_options_and_config() {
    using axiom::sfx::SfxElevation;
    using axiom::sfx::SfxMode;
    using axiom::sfx::SfxTheme;

    auto parse = [](std::vector<std::wstring> arguments) {
        return axiom::sfx::parse_sfx_command_line(arguments);
    };

    // A lone positional is the destination, which is how every pre-0.9
    // self-extractor accepted one.
    {
        const auto result = parse({L"D:\\Target"});
        AXIOM_CHECK(result.ok);
        AXIOM_CHECK(result.value.destination.has_value());
        AXIOM_CHECK(*result.value.destination == L"D:\\Target");
    }
    {
        const auto result = parse({L"--output", L"D:\\A", L"--silent", L"-y",
                                   L"--overwrite", L"skip", L"--threads", L"4",
                                   L"--include", L"*.dll", L"--include", L"*.exe"});
        AXIOM_CHECK(result.ok);
        AXIOM_CHECK(*result.value.destination == L"D:\\A");
        AXIOM_CHECK(result.value.mode == SfxMode::silent);
        AXIOM_CHECK(result.value.accept);
        AXIOM_CHECK(result.value.overwrite == axiom::ExtractOptions::Overwrite::skip);
        AXIOM_CHECK(result.value.threads == std::size_t{4});
        AXIOM_CHECK(result.value.include.size() == 2);
    }
    // --name=value and /name are equivalent spellings.
    {
        const auto result = parse({L"--output=D:\\B", L"/very-silent"});
        AXIOM_CHECK(result.ok);
        AXIOM_CHECK(*result.value.destination == L"D:\\B");
        AXIOM_CHECK(result.value.mode == SfxMode::very_silent);
    }
    AXIOM_CHECK(!parse({L"--unknown"}).ok);
    AXIOM_CHECK(!parse({L"--threads"}).ok);              // missing value
    AXIOM_CHECK(!parse({L"--threads", L"many"}).ok);     // not a number
    AXIOM_CHECK(!parse({L"--overwrite", L"maybe"}).ok);  // not a mode
    AXIOM_CHECK(!parse({L"A", L"B"}).ok);                // two destinations
    AXIOM_CHECK(!parse({L"--silent=yes"}).ok);           // flag takes no value
    AXIOM_CHECK(!parse({L"--list", L"--test"}).ok);
    AXIOM_CHECK(!parse({L"-p", L"x", L"--password-stdin"}).ok);
    AXIOM_CHECK(!parse({L"--threads", L"4097"}).ok);
    AXIOM_CHECK(!parse({L"--output="}).ok);
    AXIOM_CHECK(!parse({L"--log="}).ok);
    AXIOM_CHECK(!parse({L"--password="}).ok);

    // Configuration survives a TLV round trip unchanged.
    {
        axiom::sfx::SfxConfig config;
        config.title = "Demo";
        config.window_title = "Demo Setup";
        config.description = "Line one\nLine two";
        config.default_path = "%LOCALAPPDATA%\\Demo";
        config.license_text = "Terms apply.";
        config.require_accept = true;
        config.mode = SfxMode::silent;
        config.overwrite = axiom::ExtractOptions::Overwrite::skip;
        config.theme = SfxTheme::dark;
        config.elevation = SfxElevation::automatic;
        config.threads = 8;
        config.run_program = "setup\\install.exe";
        config.propagate_exit_code = true;
        config.auto_close = true;
        config.restore_mtime = false;

        const auto blob = axiom::sfx::encode_sfx_config(config);
        const auto decoded = axiom::sfx::decode_sfx_config(blob);
        AXIOM_CHECK(decoded.has_value());
        AXIOM_CHECK(decoded->title == config.title);
        AXIOM_CHECK(decoded->window_title == config.window_title);
        AXIOM_CHECK(decoded->description == config.description);
        AXIOM_CHECK(decoded->default_path == config.default_path);
        AXIOM_CHECK(decoded->require_accept);
        AXIOM_CHECK(decoded->mode == SfxMode::silent);
        AXIOM_CHECK(decoded->overwrite == axiom::ExtractOptions::Overwrite::skip);
        AXIOM_CHECK(decoded->theme == SfxTheme::dark);
        AXIOM_CHECK(decoded->elevation == SfxElevation::automatic);
        AXIOM_CHECK(decoded->threads == 8);
        AXIOM_CHECK(decoded->run_program == config.run_program);
        AXIOM_CHECK(decoded->propagate_exit_code);
        AXIOM_CHECK(decoded->auto_close);
        AXIOM_CHECK(!decoded->restore_mtime);

        // Truncation, a bad magic, and an unknown tag are all refused rather
        // than partially honoured.
        AXIOM_CHECK(!axiom::sfx::decode_sfx_config(
            std::span<const std::uint8_t>(blob.data(), blob.size() - 3)));
        auto corrupted = blob;
        corrupted[0] = 'X';
        AXIOM_CHECK(!axiom::sfx::decode_sfx_config(corrupted));
        auto unknown_tag = blob;
        unknown_tag.push_back(0xFE);  // tag low byte
        unknown_tag.push_back(0x00);  // tag high byte
        unknown_tag.push_back(4);
        unknown_tag.push_back(0);
        unknown_tag.push_back(0);
        unknown_tag.push_back(0);
        for (int index = 0; index < 4; ++index) unknown_tag.push_back(0);
        AXIOM_CHECK(!axiom::sfx::decode_sfx_config(unknown_tag));
        auto duplicate_tag = blob;
        duplicate_tag.insert(duplicate_tag.end(), {1, 0, 1, 0, 0, 0, 'x'});
        AXIOM_CHECK(!axiom::sfx::decode_sfx_config(duplicate_tag));
    }

    {
        axiom::sfx::SfxConfig invalid;
        invalid.threads = 4097;
        std::string error;
        AXIOM_CHECK(!axiom::sfx::sfx_validate_config(invalid, error));
        expect_throws([&] { (void)axiom::sfx::encode_sfx_config(invalid); });
        invalid = {};
        invalid.title = "bad";
        invalid.title.push_back(static_cast<char>(0xC3));
        expect_throws([&] { (void)axiom::sfx::encode_sfx_config(invalid); });
    }

    // The authoring format, including the BOM every Windows editor writes.
    {
        const std::string text =
            "\xEF\xBB\xBF# comment\n"
            "[presentation]\n"
            "title = Demo Package\n"
            "description = First\\nSecond\n"
            "\n"
            "mode = silent\n"
            "threads = 3\n"
            "open_destination = no\n";
        const auto parsed = axiom::sfx::parse_sfx_config_text(text);
        AXIOM_CHECK(parsed.ok);
        AXIOM_CHECK(parsed.value.title == "Demo Package");
        AXIOM_CHECK(parsed.value.description == "First\nSecond");
        AXIOM_CHECK(parsed.value.mode == SfxMode::silent);
        AXIOM_CHECK(parsed.value.threads == 3);
        AXIOM_CHECK(!parsed.value.open_destination);
    }
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("nonsense\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("unknown_key = 1\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("mode = loud\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("auto_close = perhaps\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("[presentation\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("title = one\ntitle = two\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("threads = 4097\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text(
        "run_program = ..\\setup.exe\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text(
        "run_program = C:\\setup.exe\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text(
        "run_program = setup.exe\nwait_for_exit = false\npropagate_exit_code = true\n").ok);
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text(
        "allow_file_selection = true\n").ok);
    std::string invalid_utf8 = "title = bad";
    invalid_utf8.push_back(static_cast<char>(0xC3));
    invalid_utf8.push_back('\n');
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text(invalid_utf8).ok);
    // require_accept without a license would gate on an empty dialog.
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text("require_accept = yes\n").ok);
    // The unattended-elevated-run chain is refused as a combination.
    AXIOM_CHECK(!axiom::sfx::parse_sfx_config_text(
        "mode = very_silent\nelevation = require\nrun_program = a.exe\n").ok);

    // Destination templates are checked at creation time, not on the user's
    // machine, and a traversal is never legitimate.
    {
        std::string error;
        AXIOM_CHECK(axiom::sfx::sfx_validate_path_template("%ProgramFiles%\\App",
                                                           error));
        AXIOM_CHECK(axiom::sfx::sfx_validate_path_template("%SFXDIR%\\%SFXNAME%",
                                                           error));
        AXIOM_CHECK(!axiom::sfx::sfx_validate_path_template("%WINDIR%\\x", error));
        AXIOM_CHECK(!axiom::sfx::sfx_validate_path_template("%TEMP%\\..\\..\\x",
                                                            error));
        AXIOM_CHECK(!axiom::sfx::sfx_validate_path_template("%TEMP", error));
    }
}

// A configuration blob survives packaging and comes back out of the executable.
void test_sfx_config_packaging() {
    const auto root = make_temp_dir();
    const auto source = root / "payload";
    fs::create_directories(source);
    write_all(source / "file.txt", bytes_from_string("configured sfx"));
    const auto archive = root / "payload.axar";
    axiom::create_archive({source}, archive);

    axiom::sfx::SfxConfig config;
    config.title = "Packaged";
    config.default_path = "%LOCALAPPDATA%\\Packaged";
    config.auto_close = true;
    const auto blob = axiom::sfx::encode_sfx_config(config);

    const auto stub_bytes = synthetic_pe_stub();
    const auto packaged = root / "configured.exe";
    axiom::create_sfx_archive(archive, std::span<const std::uint8_t>(stub_bytes),
                              packaged, nullptr, 0,
                              std::span<const std::uint8_t>(blob));

    const auto located = axiom::sfx_locate_payload(packaged);
    AXIOM_CHECK(located.has_value());
    AXIOM_CHECK(located->config_size == blob.size());
    AXIOM_CHECK(located->config_offset == stub_bytes.size() +
                                              axiom::kSfxDescriptorSize);
    AXIOM_CHECK(located->payload_offset ==
                located->config_offset + blob.size());

    const auto recovered = axiom::sfx_archive_config(packaged);
    AXIOM_CHECK(recovered.has_value());
    AXIOM_CHECK(*recovered == blob);
    const auto decoded = axiom::sfx::decode_sfx_config(*recovered);
    AXIOM_CHECK(decoded.has_value());
    AXIOM_CHECK(decoded->title == "Packaged");
    AXIOM_CHECK(decoded->auto_close);

    // The archive is still readable through the wrapper with a config present.
    AXIOM_CHECK(!axiom::list_archive(packaged).empty());

    // And it still survives signing.
    const auto signed_packaged = root / "configured-signed.exe";
    write_all(signed_packaged, with_appended_certificate(read_all(packaged)));
    const auto after = axiom::sfx_archive_config(signed_packaged);
    AXIOM_CHECK(after.has_value());
    AXIOM_CHECK(*after == blob);

    std::error_code error;
    fs::remove_all(root, error);
}

// Password-encrypted archives: blocks are sealed, plaintext never hits disk, the
// right password round-trips, and wrong password / tampering are rejected.
void test_archive_encryption() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src / "sub");
    const auto secret = bytes_from_string("top secret payload " + std::string(3000, 'S'));
    write_all(src / "secret.txt", secret);
    const auto blob = bytes_from_string(std::string(1500, '\x7f'));
    write_all(src / "sub" / "data.bin", blob);

    axiom::CompressionOptions opt;
    opt.block_size = 1024;  // multiple sealed blocks
    opt.password = "hunter2 correct horse";
    const auto archive = root / "enc.axar";
    axiom::create_archive({src}, archive, opt);

    AXIOM_CHECK(axiom::archive_is_encrypted(archive));
    AXIOM_CHECK(axiom::archive_encryption_mode(archive) ==
                axiom::ArchiveEncryptionMode::data_only);
    AXIOM_CHECK(axiom::list_archive(archive).size() >= 2);  // names readable w/o password

    // Wrong or missing password is rejected before any block is read.
    {
        axiom::ExtractOptions x;
        x.password = "wrong password";
        expect_throws([&] { axiom::extract_archive(archive, root / "bad", x); });
        axiom::DecompressionOptions d;  // no password at all
        expect_throws([&] { axiom::test_archive(archive, d); });
    }

    // Correct password round-trips through test + extract.
    {
        axiom::DecompressionOptions d;
        d.password = opt.password;
        axiom::test_archive(archive, d);
        axiom::ExtractOptions x;
        x.password = opt.password;
        const auto dest = root / "out";
        axiom::extract_archive(archive, dest, x);
        AXIOM_CHECK(read_all(dest / "src" / "secret.txt") == secret);
        AXIOM_CHECK(read_all(dest / "src" / "sub" / "data.bin") == blob);
    }

    // The recognizable plaintext marker must not appear anywhere in the archive.
    {
        const auto raw = read_all(archive);
        const std::string marker = "top secret payload";
        const auto* needle = reinterpret_cast<const std::uint8_t*>(marker.data());
        AXIOM_CHECK(std::search(raw.begin(), raw.end(), needle, needle + marker.size()) == raw.end());
    }

    // Tampering with a ciphertext byte must fail authentication, not corrupt silently.
    {
        auto raw = read_all(archive);
        AXIOM_CHECK(raw.size() > 60);
        raw[50] ^= 0xFFu;  // inside the first sealed block
        const auto bad = root / "tampered.axar";
        write_all(bad, raw);
        axiom::DecompressionOptions d;
        d.password = opt.password;
        expect_throws([&] { axiom::test_archive(bad, d); });
    }

    // Editing an encrypted archive: add a file (re-sealed under the same key) with the
    // right password works; a wrong password is rejected before writing.
    {
        write_all(src / "added.txt", bytes_from_string("added under encryption"));
        axiom::CompressionOptions a;
        a.password = "totally wrong";
        const std::vector<axiom::ArchiveInput> encrypted_add = {
            {src / "added.txt", "src/sub/added.txt"}};
        expect_throws([&] { axiom::add_to_archive(encrypted_add, archive, a); });

        a.password = opt.password;
        axiom::add_to_archive(encrypted_add, archive, a);
        AXIOM_CHECK(axiom::archive_is_encrypted(archive));

        axiom::CompressionOptions wrong_move;
        wrong_move.password = "wrong";
        const auto before_wrong_move = read_all(archive);
        expect_throws([&] {
            axiom::move_archive_entries(
                archive, {{"src/sub/added.txt", "src/sub/moved.txt"}}, wrong_move);
        });
        AXIOM_CHECK(read_all(archive) == before_wrong_move);
        axiom::move_archive_entries(
            archive, {{"src/sub/added.txt", "src/sub/moved.txt"}}, a);

        axiom::DecompressionOptions d;
        d.password = opt.password;
        axiom::test_archive(archive, d);  // old and new blocks both verify
        axiom::ExtractOptions x;
        x.password = opt.password;
        const auto dest = root / "out2";
        axiom::extract_archive(archive, dest, x);
        AXIOM_CHECK(read_all(dest / "src" / "sub" / "moved.txt") ==
                    bytes_from_string("added under encryption"));
        AXIOM_CHECK(read_all(dest / "src" / "secret.txt") == secret);  // original intact

        const auto selected = root / "selected-encrypted";
        axiom::ExtractOptions wrong_extract;
        wrong_extract.password = "wrong";
        expect_throws([&] {
            axiom::extract_entries(
                archive, {"src/sub/moved.txt"}, root / "selected-wrong", wrong_extract);
        });
        axiom::extract_entries(archive, {"src/sub/moved.txt"}, selected, x);
        AXIOM_CHECK(read_all(selected / "src" / "sub" / "moved.txt") ==
                    bytes_from_string("added under encryption"));
    }

    // A comment change preserves the encryption metadata (would otherwise orphan the
    // still-encrypted blocks).
    {
        axiom::set_archive_comment(archive, "encrypted backup");
        AXIOM_CHECK(axiom::archive_is_encrypted(archive));
        AXIOM_CHECK(axiom::archive_comment(archive) == "encrypted backup");
        axiom::DecompressionOptions d;
        d.password = opt.password;
        axiom::test_archive(archive, d);
    }

    // Repack rebuilds and re-seals; the archive stays encrypted and readable.
    {
        axiom::CompressionOptions r;
        r.password = opt.password;
        axiom::repack_archive(archive, r);
        axiom::DecompressionOptions d;
        d.password = opt.password;
        axiom::test_archive(archive, d);
        axiom::ExtractOptions x;
        x.password = opt.password;
        const auto dest = root / "out3";
        axiom::extract_archive(archive, dest, x);
        AXIOM_CHECK(read_all(dest / "src" / "secret.txt") == secret);
        AXIOM_CHECK(read_all(dest / "src" / "sub" / "moved.txt") ==
                    bytes_from_string("added under encryption"));
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_encryption_v2_password_slots() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto payload = bytes_from_string("slot-protected payload " + std::string(4000, 'P'));
    write_all(src / "payload.bin", payload);

    axiom::CompressionOptions options;
    options.block_size = 1024;
    options.password = "slot-one";
    const auto archive = root / "slots.axar";
    axiom::create_archive({src}, archive, options);
    const auto initial_blocks = axar_block_region(archive);
    axiom::DecompressionOptions test_options;
    test_options.password = options.password;
    axiom::test_archive(archive, test_options);

    axiom::add_archive_password(archive, "slot-one", "slot-two");
    test_options.password = "slot-two";
    axiom::test_archive(archive, test_options);
    test_options.password = "slot-one";
    axiom::test_archive(archive, test_options);

    axiom::change_archive_password(archive, "slot-one", "slot-three");
    test_options.password = "slot-three";
    axiom::test_archive(archive, test_options);
    test_options.password = "slot-one";
    expect_throws([&] { axiom::test_archive(archive, test_options); });

    axiom::remove_archive_password(archive, "slot-three", "slot-two");
    test_options.password = "slot-two";
    expect_throws([&] { axiom::test_archive(archive, test_options); });
    test_options.password = "slot-three";
    axiom::test_archive(archive, test_options);
    AXIOM_CHECK(axar_block_region(archive) == initial_blocks);

    const auto before_wrong_password = read_all(archive);
    expect_throws([&] {
        axiom::add_archive_password(archive, "not-the-password", "unused");
    });
    AXIOM_CHECK(read_all(archive) == before_wrong_password);
    expect_throws([&] {
        axiom::remove_archive_password(archive, "slot-three", "slot-three");
    });
    AXIOM_CHECK(read_all(archive) == before_wrong_password);

    const auto key = axiom::generate_archive_signing_key();
    axiom::CompressionOptions signing_options;
    signing_options.password = "slot-three";
    axiom::sign_archive(archive, key, signing_options);
    auto signature = axiom::verify_archive_signature(archive, "slot-three");
    AXIOM_CHECK(signature.present);
    AXIOM_CHECK(signature.valid);
    axiom::add_archive_password(archive, "slot-three", "slot-four");
    signature = axiom::verify_archive_signature(archive, "slot-four");
    AXIOM_CHECK(!signature.present);
    test_options.password = "slot-four";
    axiom::test_archive(archive, test_options);

    // The directory remains parseable without a password, but a corrupted wrapped
    // data key must fail before any encrypted block is decoded.
    {
        auto raw = read_all(archive);
        constexpr std::array<std::uint8_t, 8> magic = {
            'A', 'X', 'I', 'O', 'M', 'E', '2', 0};
        const auto found = std::search(raw.begin(), raw.end(), magic.begin(), magic.end());
        AXIOM_CHECK(found != raw.end());
        const auto magic_offset = static_cast<std::size_t>(found - raw.begin());
        AXIOM_CHECK(magic_offset + 60 < raw.size());
        raw[magic_offset + 60] ^= 0x80u;
        const auto corrupt = root / "corrupt-slot.axar";
        write_all(corrupt, raw);
        auto corrupted_slot = test_options;
        corrupted_slot.password = "slot-three";
        expect_throws([&] { axiom::test_archive(corrupt, corrupted_slot); });
    }

    // Recovery data is rebuilt around a metadata-only rekey and remains usable.
    {
        axiom::CompressionOptions recovery_options = options;
        recovery_options.password = "recovery-one";
        recovery_options.recovery_percent = 15;
        const auto recovery_archive = root / "recovery-slots.axar";
        axiom::create_archive({src}, recovery_archive, recovery_options);
        AXIOM_CHECK(axiom::archive_recovery_info(recovery_archive).present);
        axiom::add_archive_password(recovery_archive, "recovery-one", "recovery-two");
        AXIOM_CHECK(axiom::archive_recovery_info(recovery_archive).present);
        axiom::DecompressionOptions recovered;
        recovered.password = "recovery-two";
        axiom::test_archive(recovery_archive, recovered);
    }

    // A v4 legacy encrypted archive remains readable and migrates without changing
    // its encrypted block bytes when a password slot is added.
    {
        axiom::CompressionOptions legacy = options;
        legacy.password = "legacy-one";
        legacy.use_encryption_v2 = false;
        const auto legacy_archive = root / "legacy.axar";
        axiom::create_archive({src}, legacy_archive, legacy);
        const auto legacy_blocks = axar_block_region(legacy_archive);
        axiom::DecompressionOptions legacy_test;
        legacy_test.password = "legacy-one";
        axiom::test_archive(legacy_archive, legacy_test);
        axiom::add_archive_password(legacy_archive, "legacy-one", "legacy-two");
        legacy_test.password = "legacy-two";
        axiom::test_archive(legacy_archive, legacy_test);
        AXIOM_CHECK(axar_block_region(legacy_archive) == legacy_blocks);
    }

    // The old v4 encrypted-directory preamble remains readable and migrates to
    // v2 before any password-slot operation changes the directory protection.
    {
        axiom::CompressionOptions legacy_directory = options;
        legacy_directory.password = "legacy-directory-one";
        legacy_directory.encrypt_header = true;
        legacy_directory.use_encryption_v2 = false;
        const auto legacy_directory_archive = root / "legacy-directory.axar";
        axiom::create_archive({src}, legacy_directory_archive, legacy_directory);
        expect_throws([&] { axiom::list_archive(legacy_directory_archive); });
        AXIOM_CHECK(axiom::list_archive(
                        legacy_directory_archive, legacy_directory.password).size() >= 2);
        axiom::add_archive_password(
            legacy_directory_archive, "legacy-directory-one", "legacy-directory-two");
        AXIOM_CHECK(axiom::list_archive(
                        legacy_directory_archive, "legacy-directory-one").size() >= 2);
        AXIOM_CHECK(axiom::list_archive(
                        legacy_directory_archive, "legacy-directory-two").size() >= 2);
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Directory encryption (--encrypt-names): the whole central directory is sealed, so
// names/sizes are hidden and even listing needs the password.
void test_archive_encrypted_directory() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto secret = bytes_from_string("hidden payload " + std::string(2000, 'H'));
    write_all(src / "secret_name.txt", secret);

    axiom::CompressionOptions opt;
    opt.block_size = 1024;
    opt.password = "directory pass word";
    opt.encrypt_header = true;
    const auto archive = root / "hp.axar";
    axiom::create_archive({src}, archive, opt);
    const auto initial_encrypted_blocks = axar_encrypted_block_region(archive);

    AXIOM_CHECK(axiom::archive_is_encrypted(archive));  // detectable without a password
    AXIOM_CHECK(axiom::archive_encryption_mode(archive) ==
                axiom::ArchiveEncryptionMode::data_and_directory);

    const std::string original_password = opt.password;
    axiom::add_archive_password(archive, original_password, "directory second");
    AXIOM_CHECK(axiom::list_archive(archive, "directory second").size() >= 2);
    axiom::change_archive_password(archive, original_password, "directory changed");
    expect_throws([&] { (void)axiom::list_archive(archive, original_password); });
    opt.password = "directory changed";

    axiom::set_archive_comment(archive, "directory edit", opt);
    AXIOM_CHECK(axiom::archive_comment(archive, opt.password) == "directory edit");

    // Listing is refused without (or with a wrong) password — the directory is sealed.
    expect_throws([&] { (void)axiom::list_archive(archive); });
    expect_throws([&] { (void)axiom::list_archive(archive, "wrong"); });

    {
        const auto entries = axiom::list_archive(archive, opt.password);
        bool found = false;
        for (const auto& e : entries) {
            found = found || e.path == "src/secret_name.txt";
        }
        AXIOM_CHECK(found);
    }

    // The file name must not appear in plaintext anywhere in the archive.
    {
        const auto raw = read_all(archive);
        const std::string marker = "secret_name.txt";
        const auto* needle = reinterpret_cast<const std::uint8_t*>(marker.data());
        AXIOM_CHECK(std::search(raw.begin(), raw.end(), needle, needle + marker.size()) == raw.end());
    }

    // Test + extract need the password and reproduce the bytes; wrong password fails.
    {
        axiom::DecompressionOptions d;
        d.password = opt.password;
        axiom::test_archive(archive, d);
        axiom::ExtractOptions x;
        x.password = opt.password;
        const auto dest = root / "out";
        axiom::extract_archive(archive, dest, x);
        AXIOM_CHECK(read_all(dest / "src" / "secret_name.txt") == secret);

        axiom::DecompressionOptions bad;
        bad.password = "nope";
        expect_throws([&] { axiom::test_archive(archive, bad); });
    }

    {
        const auto key = axiom::generate_archive_signing_key();
        axiom::CompressionOptions signing_options;
        signing_options.password = opt.password;
        axiom::sign_archive(archive, key, signing_options);
        const auto signed_info = axiom::verify_archive_signature(archive, opt.password);
        AXIOM_CHECK(signed_info.present);
        AXIOM_CHECK(signed_info.valid);
        axiom::add_archive_password(archive, opt.password, "directory final");
        const auto unsigned_info =
            axiom::verify_archive_signature(archive, "directory final");
        AXIOM_CHECK(!unsigned_info.present);
        opt.password = "directory final";
        axiom::DecompressionOptions post_rekey;
        post_rekey.password = opt.password;
        axiom::test_archive(archive, post_rekey);
    }
    AXIOM_CHECK(axar_encrypted_block_region(archive) == initial_encrypted_blocks);

    // Direct volume reads preserve sealed-directory and block encryption. The
    // original archive is absent, so the password-protected directory and data
    // must both be read across numbered part boundaries.
    const auto volume_info = axiom::create_archive_volumes(archive, 300, 1);
    AXIOM_CHECK(volume_info.data_volumes > 1);
    const auto first_part = root / "hp.part001.axar";
    std::error_code remove_error;
    AXIOM_CHECK(fs::remove(archive, remove_error));
    AXIOM_CHECK(axiom::list_archive(first_part, opt.password).size() >= 2);
    axiom::DecompressionOptions direct_test;
    direct_test.password = opt.password;
    axiom::test_archive(first_part, direct_test);
    axiom::ExtractOptions direct_extract;
    direct_extract.password = opt.password;
    const auto direct_dest = root / "volume-out";
    axiom::extract_archive(first_part, direct_dest, direct_extract);
    AXIOM_CHECK(read_all(direct_dest / "src" / "secret_name.txt") == secret);
    expect_throws([&] { (void)axiom::list_archive(first_part, "wrong"); });

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_operation_control() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);

    std::vector<std::uint8_t> payload(256 * 1024);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>('A' + (i % 19));
    }
    write_all(src / "payload.bin", payload);

    const auto archive = root / "progress.axar";
    auto control = std::make_shared<axiom::OperationControl>();
    std::uint64_t max_completed = 0;
    std::uint64_t reported_total = 0;
    bool saw_final = false;
    std::atomic_uint64_t max_compression_file_bytes = 0;
    std::atomic_uint64_t max_compressed_bytes = 0;
    std::atomic_uint64_t max_compressed_source_bytes = 0;
    std::atomic_bool saw_compression_file_path = false;
    std::atomic_bool saw_staging_throughput = false;
    std::mutex progress_samples_mutex;
    std::vector<axiom::OperationProgress> progress_samples;
    control->set_progress_callback([&](const axiom::OperationProgress& progress) {
        std::lock_guard lock(progress_samples_mutex);
        progress_samples.push_back(progress);
        max_completed = std::max(max_completed, progress.completed_bytes);
        if (progress.total_bytes > 0) {
            reported_total = progress.total_bytes;
        }
        if (progress.stage == axiom::OperationStage::finalizing &&
            progress.completed_bytes == progress.total_bytes) {
            saw_final = true;
        }
        if (progress.stage == axiom::OperationStage::compressing &&
            progress.current_file_total_bytes == payload.size()) {
            auto previous = max_compression_file_bytes.load(std::memory_order_relaxed);
            while (progress.current_file_completed_bytes > previous &&
                   !max_compression_file_bytes.compare_exchange_weak(
                       previous, progress.current_file_completed_bytes,
                       std::memory_order_relaxed)) {
            }
            if (progress.current_path.ends_with("payload.bin")) {
                saw_compression_file_path.store(true, std::memory_order_relaxed);
            }
        }
        if (progress.stage == axiom::OperationStage::reading &&
            progress.completed_bytes == 0 && progress.throughput_bytes > 0) {
            saw_staging_throughput.store(true, std::memory_order_relaxed);
        }
        max_compressed_bytes.store(
            std::max(max_compressed_bytes.load(std::memory_order_relaxed),
                     progress.compressed_bytes),
            std::memory_order_relaxed);
        max_compressed_source_bytes.store(
            std::max(max_compressed_source_bytes.load(std::memory_order_relaxed),
                     progress.compressed_source_bytes),
            std::memory_order_relaxed);
    });

    axiom::CompressionOptions options;
    options.block_size = 16 * 1024;
    options.operation = control;
    axiom::create_archive({src}, archive, options);
    AXIOM_CHECK(fs::exists(archive));
    AXIOM_CHECK(reported_total == payload.size());
    AXIOM_CHECK(max_completed == payload.size());
    AXIOM_CHECK(saw_final);
    AXIOM_CHECK(max_compression_file_bytes.load(std::memory_order_relaxed) == payload.size());
    AXIOM_CHECK(saw_compression_file_path.load(std::memory_order_relaxed));
    AXIOM_CHECK(saw_staging_throughput.load(std::memory_order_relaxed));
    AXIOM_CHECK(max_compressed_bytes.load(std::memory_order_relaxed) > 0);
    AXIOM_CHECK(max_compressed_source_bytes.load(std::memory_order_relaxed) ==
                payload.size());
    {
        std::lock_guard lock(progress_samples_mutex);
        std::sort(progress_samples.begin(), progress_samples.end(),
                  [](const auto& left, const auto& right) {
                      return left.sequence < right.sequence;
                  });
        std::uint64_t previous = 0;
        for (const auto& sample : progress_samples) {
            if (sample.stage == axiom::OperationStage::reading ||
                sample.stage == axiom::OperationStage::compressing ||
                sample.stage == axiom::OperationStage::writing) {
                AXIOM_CHECK(sample.completed_bytes >= previous);
                previous = sample.completed_bytes;
            }
        }
    }
    const auto final_snapshot = control->latest_progress();
    AXIOM_CHECK(final_snapshot.has_value());
    AXIOM_CHECK(final_snapshot->sequence > 0);
    AXIOM_CHECK(final_snapshot->completed_bytes == final_snapshot->total_bytes);
    AXIOM_CHECK(final_snapshot->compressed_bytes == fs::file_size(archive));
    AXIOM_CHECK(final_snapshot->compressed_source_bytes == payload.size());

    // A reader racing a writer must observe one whole telemetry sample, never
    // fields combined from two reports. This is the contract used by the GUI,
    // CLI, and benchmark polling displays.
    auto telemetry = std::make_shared<axiom::OperationControl>();
    std::atomic_bool writer_done = false;
    std::atomic_bool incoherent = false;
    std::jthread writer([&] {
        for (std::uint64_t value = 1; value <= 10000; ++value) {
            telemetry->report(axiom::OperationProgress{
                axiom::OperationStage::compressing, value, 10000,
                value, 10000, std::to_string(value), value, 10000, value});
        }
        writer_done.store(true, std::memory_order_release);
    });
    while (!writer_done.load(std::memory_order_acquire)) {
        const auto snapshot = telemetry->latest_progress();
        if (!snapshot) continue;
        if (snapshot->completed_bytes != snapshot->completed_items ||
            snapshot->completed_bytes != snapshot->current_file_completed_bytes ||
            snapshot->completed_bytes != snapshot->throughput_bytes ||
            snapshot->current_path != std::to_string(snapshot->completed_bytes)) {
            incoherent.store(true, std::memory_order_release);
            break;
        }
    }
    writer.join();
    AXIOM_CHECK(!incoherent.load(std::memory_order_acquire));

    // Exercise concurrent callback replacement so the portable pointer lock
    // retains the lifetime guarantees previously supplied by atomic<shared_ptr>.
    auto replaceable_callback = std::make_shared<axiom::OperationControl>();
    std::atomic_uint64_t callback_calls = 0;
    std::jthread callback_setter([&] {
        for (std::uint64_t value = 0; value < 5000; ++value) {
            replaceable_callback->set_progress_callback(
                [&](const axiom::OperationProgress&) {
                    callback_calls.fetch_add(1, std::memory_order_relaxed);
                });
            if ((value & 1u) != 0) {
                replaceable_callback->set_progress_callback({});
            }
        }
    });
    for (std::uint64_t value = 1; value <= 5000; ++value) {
        replaceable_callback->report({
            axiom::OperationStage::compressing, value, 5000,
            value, 5000, std::to_string(value), value, 5000, value});
    }
    callback_setter.join();
    replaceable_callback->set_progress_callback(
        [&](const axiom::OperationProgress&) {
            callback_calls.fetch_add(1, std::memory_order_relaxed);
        });
    replaceable_callback->report({axiom::OperationStage::finalizing,
                                  5000, 5000, 5000, 5000});
    AXIOM_CHECK(callback_calls.load(std::memory_order_relaxed) > 0);

    // Overlapping archive stages share one monotonic byte epoch. A delayed
    // reader report must not overwrite a newer codec value, while a new file
    // may reset only the per-file counter. A genuinely different phase still
    // starts its own byte epoch for in-memory benchmark passes.
    auto monotonic = std::make_shared<axiom::OperationControl>();
    axiom::OperationProgress codec_sample{
        axiom::OperationStage::compressing, 700, 1000, 1, 2,
        "first.bin", 700, 1000, 700};
    codec_sample.compressed_bytes = 200;
    codec_sample.compressed_source_bytes = 700;
    monotonic->report(codec_sample);
    monotonic->report({axiom::OperationStage::reading, 100, 1000, 0, 2,
                       "first.bin", 100, 1000, 100});
    auto monotonic_snapshot = monotonic->latest_progress();
    AXIOM_CHECK(monotonic_snapshot.has_value());
    AXIOM_CHECK(monotonic_snapshot->completed_bytes == 700);
    AXIOM_CHECK(monotonic_snapshot->compressed_bytes == 200);
    monotonic->report({axiom::OperationStage::reading, 120, 1000, 1, 2,
                       "second.bin", 0, 300, 120});
    monotonic_snapshot = monotonic->latest_progress();
    AXIOM_CHECK(monotonic_snapshot->completed_bytes == 700);
    AXIOM_CHECK(monotonic_snapshot->current_path == "second.bin");
    AXIOM_CHECK(monotonic_snapshot->current_file_completed_bytes == 0);
    monotonic->report({axiom::OperationStage::extracting, 0, 1000, 0, 2,
                       "roundtrip", 0, 1000, 0});
    monotonic_snapshot = monotonic->latest_progress();
    AXIOM_CHECK(monotonic_snapshot->completed_bytes == 0);
    AXIOM_CHECK(monotonic_snapshot->compressed_bytes == 200);

    const auto cancelled_archive = root / "cancelled.axar";
    auto cancelled = std::make_shared<axiom::OperationControl>();
    cancelled->request_cancel();
    options.operation = cancelled;
    expect_throws([&] { axiom::create_archive({src}, cancelled_archive, options); });
    AXIOM_CHECK(!fs::exists(cancelled_archive));
    // Temporaries have unpredictable names now: none may be left beside the archive.
    for (const auto& item : fs::directory_iterator(root)) {
        AXIOM_CHECK(item.path().filename().string().find("cancelled.axar.") != 0 ||
                    item.path().extension() != ".tmp");
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_archive_timestamp_conversion() {
    // Archive timestamps remain whole Unix seconds, but conversion between the
    // filesystem and system clocks must work without chrono::clock_cast.
    for (const std::int64_t seconds : {
             std::int64_t{-1}, std::int64_t{0}, std::int64_t{1},
             std::int64_t{1609459200}, std::int64_t{4102444800}}) {
        const auto restored = axiom::to_unix_seconds(
            axiom::from_unix_seconds(seconds));
#if defined(_WIN32)
        // Windows converts by the fixed FILETIME offset: exact, every time.
        AXIOM_CHECK(restored == seconds);
        AXIOM_CHECK(axiom::from_unix_seconds(seconds) == axiom::from_unix_seconds(seconds));
#else
        AXIOM_CHECK(std::llabs(restored - seconds) <= 1);
#endif
    }
#if defined(_WIN32)
    // 1970-01-01 is 11,644,473,600 s after 1601-01-01, the FILETIME epoch.
    AXIOM_CHECK(axiom::from_unix_seconds(0).time_since_epoch().count() == 116444736000000000);
    // Part of a second is dropped toward the past, also before 1970.
    using Ticks = fs::file_time_type::duration;
    AXIOM_CHECK(axiom::to_unix_seconds(fs::file_time_type(Ticks(116444736000000000 + 9999999))) == 0);
    AXIOM_CHECK(axiom::to_unix_seconds(fs::file_time_type(Ticks(116444736000000000 - 1))) == -1);
    // A hostile stored value clamps instead of overflowing.
    (void)axiom::from_unix_seconds(std::numeric_limits<std::int64_t>::max());
    (void)axiom::from_unix_seconds(std::numeric_limits<std::int64_t>::min());
#endif
}

void test_compression_estimator() {
    const auto root = make_temp_dir();
    const auto src = root / "estimate-src";
    fs::create_directories(src / "nested");
    write_all(src / "repeated.txt", bytes_from_string(std::string(256 * 1024, 'A')));
    std::vector<std::uint8_t> varied(128 * 1024);
    for (std::size_t index = 0; index < varied.size(); ++index) {
        varied[index] = static_cast<std::uint8_t>((index * 131u + index / 17u) & 0xffu);
    }
    write_all(src / "nested" / "varied.bin", varied);
    write_all(src / "empty.dat", {});

    auto control = std::make_shared<axiom::OperationControl>();
    bool saw_scanning = false;
    bool saw_estimating = false;
    control->set_progress_callback([&](const axiom::OperationProgress& progress) {
        saw_scanning = saw_scanning || progress.stage == axiom::OperationStage::scanning;
        saw_estimating = saw_estimating || progress.stage == axiom::OperationStage::estimating;
    });

    axiom::CompressionEstimateOptions options;
    axiom::apply_compression_level(options.compression, 3);
    options.compression.operation = control;
    options.sample_budget = 1u << 20;
    options.sample_chunk_size = 64u << 10;
    options.time_budget = std::chrono::seconds(10);
    std::uint64_t last_snapshot_bytes = 0;
    std::size_t snapshot_count = 0;
    bool snapshots_monotonic = true;
    axiom::CompressionEstimateSnapshot final_snapshot;
    std::optional<axiom::CompressionEstimateSnapshot> first_snapshot;
    bool phases_monotonic = true;
    bool progress_monotonic = true;
    bool saw_measured_refinement = false;
    options.progress_callback = [&](const axiom::CompressionEstimateSnapshot& snapshot) {
        snapshots_monotonic = snapshots_monotonic &&
            snapshot.sampled_bytes >= last_snapshot_bytes;
        last_snapshot_bytes = snapshot.sampled_bytes;
        if (!first_snapshot) first_snapshot = snapshot;
        if (snapshot_count != 0) {
            phases_monotonic = phases_monotonic &&
                static_cast<int>(snapshot.phase) >=
                    static_cast<int>(final_snapshot.phase);
            progress_monotonic = progress_monotonic &&
                snapshot.progress + 1e-9 >= final_snapshot.progress;
        }
        saw_measured_refinement = saw_measured_refinement ||
            (snapshot.phase == axiom::EstimatePhase::measuring &&
             !snapshot.provisional);
        final_snapshot = snapshot;
        ++snapshot_count;
    };
    const auto estimate = axiom::estimate_compression({src}, options);
    AXIOM_CHECK(estimate.source_bytes == 384u * 1024u);
    AXIOM_CHECK(estimate.sampled_bytes == estimate.source_bytes);
    AXIOM_CHECK(estimate.file_count == 3);
    AXIOM_CHECK(estimate.item_count >= estimate.file_count);
    AXIOM_CHECK(estimate.estimated_archive_bytes > 0);
    AXIOM_CHECK(estimate.estimated_low_bytes <= estimate.estimated_archive_bytes);
    AXIOM_CHECK(estimate.estimated_high_bytes >= estimate.estimated_archive_bytes);
    AXIOM_CHECK(estimate.estimated_ratio > 0.0);
    AXIOM_CHECK(estimate.sample_coverage == 1.0);
    AXIOM_CHECK(saw_scanning);
    AXIOM_CHECK(saw_estimating);
    AXIOM_CHECK(snapshot_count > 1);
    AXIOM_CHECK(snapshots_monotonic);
    AXIOM_CHECK(final_snapshot.sampled_bytes == estimate.sampled_bytes);
    AXIOM_CHECK(final_snapshot.estimated_archive_bytes ==
                estimate.estimated_archive_bytes);
    // A figure is on screen before any byte is compressed: the first update
    // is a file-type guess published while the file list is read.
    AXIOM_CHECK(first_snapshot.has_value());
    AXIOM_CHECK(first_snapshot->phase == axiom::EstimatePhase::scanning);
    AXIOM_CHECK(first_snapshot->provisional);
    AXIOM_CHECK(first_snapshot->sampled_bytes == 0);
    AXIOM_CHECK(first_snapshot->estimated_archive_bytes > 0);
    AXIOM_CHECK(first_snapshot->estimated_low_bytes <=
                first_snapshot->estimated_archive_bytes);
    AXIOM_CHECK(first_snapshot->estimated_high_bytes >=
                first_snapshot->estimated_archive_bytes);
    AXIOM_CHECK(first_snapshot->window_ms == 10000);
    AXIOM_CHECK(saw_measured_refinement);
    AXIOM_CHECK(phases_monotonic);
    AXIOM_CHECK(progress_monotonic);
    AXIOM_CHECK(final_snapshot.phase == axiom::EstimatePhase::complete);
    AXIOM_CHECK(!final_snapshot.provisional);
    AXIOM_CHECK(final_snapshot.progress == 1.0);
    AXIOM_CHECK(final_snapshot.file_count == 3);

    auto actual_options = options.compression;
    actual_options.operation.reset();
    const auto actual_axar = root / "estimate-actual.axar";
    axiom::create_archive({src}, actual_axar, actual_options);
    const std::uint64_t actual_axar_size = fs::file_size(actual_axar);
    AXIOM_CHECK(estimate.estimated_archive_bytes <= actual_axar_size * 2);
    AXIOM_CHECK(actual_axar_size <= estimate.estimated_archive_bytes * 2);

    auto repeated = options;
    repeated.compression.operation.reset();
    const auto second = axiom::estimate_compression({src}, repeated);
    AXIOM_CHECK(second.estimated_archive_bytes == estimate.estimated_archive_bytes);
    AXIOM_CHECK(second.estimated_low_bytes == estimate.estimated_low_bytes);
    AXIOM_CHECK(second.estimated_high_bytes == estimate.estimated_high_bytes);

    std::vector<axiom::CompressionEstimateCurveCandidate> curve_candidates;
    for (const int level : {5, 1, 9}) {
        axiom::CompressionOptions compression;
        axiom::apply_compression_level(compression, level);
        curve_candidates.push_back({level, std::move(compression)});
    }
    std::size_t curve_snapshot_count = 0;
    std::uint64_t last_curve_evaluations = 0;
    bool curve_progress_monotonic = true;
    // Every evaluation is checked below, so the curve must not race the clock:
    // under a sanitizer build the time budget ran out first and the estimator
    // rightly left candidates unvisited.
    auto unhurried = repeated;
    unhurried.time_budget = std::chrono::milliseconds{0};
    const auto curve = axiom::estimate_compression_curve(
        {src}, unhurried, curve_candidates,
        [&](const axiom::CompressionEstimateCurveResult& snapshot) {
            curve_progress_monotonic =
                curve_progress_monotonic &&
                snapshot.completed_evaluations >=
                    last_curve_evaluations;
            last_curve_evaluations =
                snapshot.completed_evaluations;
            ++curve_snapshot_count;
        });
    AXIOM_CHECK(curve.complete);
    AXIOM_CHECK(curve.phase == axiom::EstimatePhase::complete);
    AXIOM_CHECK(!curve.provisional);
    AXIOM_CHECK(curve.source_bytes == estimate.source_bytes);
    AXIOM_CHECK(curve.sampled_bytes == estimate.source_bytes);
    AXIOM_CHECK(curve.points.size() == curve_candidates.size());
    AXIOM_CHECK(curve.completed_evaluations ==
                curve.total_evaluations);
    AXIOM_CHECK(curve_snapshot_count > curve.points.size());
    AXIOM_CHECK(curve_progress_monotonic);
    for (std::size_t index = 0; index < curve.points.size(); ++index) {
        const auto& point = curve.points[index];
        AXIOM_CHECK(point.level == curve_candidates[index].level);
        AXIOM_CHECK(point.complete);
        AXIOM_CHECK(point.sampled_bytes == curve.sampled_bytes);
        AXIOM_CHECK(point.completed_probes == point.total_probes);
        AXIOM_CHECK(point.estimated_archive_bytes > 0);
        AXIOM_CHECK(point.estimated_low_bytes <=
                    point.estimated_archive_bytes);
        AXIOM_CHECK(point.estimated_high_bytes >=
                    point.estimated_archive_bytes);
    }
    const auto level_one = std::find_if(
        curve.points.begin(), curve.points.end(),
        [](const auto& point) { return point.level == 1; });
    const auto level_nine = std::find_if(
        curve.points.begin(), curve.points.end(),
        [](const auto& point) { return point.level == 9; });
    AXIOM_CHECK(level_one != curve.points.end());
    AXIOM_CHECK(level_nine != curve.points.end());
    AXIOM_CHECK(level_nine->estimated_archive_bytes <=
                level_one->estimated_archive_bytes);

    auto cancelled_curve_options = repeated;
    cancelled_curve_options.compression.operation =
        std::make_shared<axiom::OperationControl>();
    expect_throws([&] {
        (void)axiom::estimate_compression_curve(
            {src}, cancelled_curve_options, curve_candidates,
            [operation =
                 cancelled_curve_options.compression.operation](
                const axiom::CompressionEstimateCurveResult&) {
                operation->request_cancel();
            });
    });

    const auto uniform = root / "adaptive-uniform.bin";
    write_all(uniform, std::vector<std::uint8_t>(16u << 20, 0x5a));
    axiom::CompressionEstimateOptions adaptive;
    axiom::apply_compression_level(adaptive.compression, 1);
    adaptive.sample_budget = 8u << 20;
    adaptive.sample_chunk_size = 256u << 10;
    adaptive.time_budget = std::chrono::seconds(20);
    const auto adaptive_estimate = axiom::estimate_compression({uniform}, adaptive);
    AXIOM_CHECK(adaptive_estimate.source_bytes == (16u << 20));
    AXIOM_CHECK(adaptive_estimate.sampled_bytes >= (4u << 20));
    AXIOM_CHECK(adaptive_estimate.sampled_bytes < adaptive.sample_budget);
    AXIOM_CHECK(adaptive_estimate.confidence == axiom::EstimateConfidence::high);
    AXIOM_CHECK(adaptive_estimate.confidence_margin_percent <= 2.5);

    std::vector<axiom::CompressionEstimateCurveCandidate>
        confidence_curve_candidates;
    for (const int level : {1, 5, 9}) {
        axiom::CompressionOptions compression;
        axiom::apply_compression_level(compression, level);
        confidence_curve_candidates.push_back({level, std::move(compression)});
    }
    auto confidence_curve_options = adaptive;
    confidence_curve_options.stop_when_high_confidence = true;
    // This assertion is sampling-bound rather than wall-clock-bound. A Debug
    // build can take longer per probe, so leave the estimator's hard sample
    // budget in control while checking early confidence stopping.
    confidence_curve_options.time_budget = std::chrono::milliseconds(0);
    const auto confidence_curve = axiom::estimate_compression_curve(
        {uniform}, confidence_curve_options, confidence_curve_candidates, {});
    AXIOM_CHECK(confidence_curve.complete);
    AXIOM_CHECK(confidence_curve.reached_high_confidence);
    AXIOM_CHECK(confidence_curve.sampled_bytes <
                confidence_curve.planned_sample_bytes);
    AXIOM_CHECK(confidence_curve.completed_evaluations <
                confidence_curve.total_evaluations);
    for (const auto& point : confidence_curve.points) {
        AXIOM_CHECK(point.confidence == axiom::EstimateConfidence::high);
        AXIOM_CHECK(point.sampled_bytes == confidence_curve.sampled_bytes);
    }

    const auto heterogeneous = root / "adaptive-heterogeneous.bin";
    std::vector<std::uint8_t> mixed(16u << 20, 0x41);
    std::uint32_t random = 0x9e3779b9u;
    for (std::size_t index = mixed.size() / 2; index < mixed.size(); ++index) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        mixed[index] = static_cast<std::uint8_t>(random);
    }
    write_all(heterogeneous, mixed);
    const auto heterogeneous_estimate =
        axiom::estimate_compression({heterogeneous}, adaptive);
    AXIOM_CHECK(heterogeneous_estimate.sampled_bytes == adaptive.sample_budget);
    AXIOM_CHECK(heterogeneous_estimate.confidence != axiom::EstimateConfidence::high);
    AXIOM_CHECK(heterogeneous_estimate.confidence_margin_percent > 2.5);

    const auto bounded_heterogeneous_curve = axiom::estimate_compression_curve(
        {heterogeneous}, confidence_curve_options,
        confidence_curve_candidates, {});
    AXIOM_CHECK(bounded_heterogeneous_curve.complete);
    AXIOM_CHECK(!bounded_heterogeneous_curve.reached_high_confidence);
    AXIOM_CHECK(bounded_heterogeneous_curve.sampled_bytes ==
                bounded_heterogeneous_curve.planned_sample_bytes);
    AXIOM_CHECK(bounded_heterogeneous_curve.completed_evaluations ==
                bounded_heterogeneous_curve.total_evaluations);
    AXIOM_CHECK(std::any_of(
        bounded_heterogeneous_curve.points.begin(),
        bounded_heterogeneous_curve.points.end(),
        [](const auto& point) {
            return point.confidence != axiom::EstimateConfidence::high;
        }));

    // Many small files are measured as the solid stream packs them, and
    // byte-identical files are counted once, as the writer stores them.
    const auto tree = root / "estimate-tree";
    fs::create_directories(tree / "copy");
    std::uint64_t tree_bytes = 0;
    for (int index = 0; index < 96; ++index) {
        std::string text;
        for (int line = 0; line < 60; ++line) {
            text += "record " + std::to_string(index * 131 + line * 17) +
                    ": the quick brown fox jumps over the lazy dog\n";
        }
        const auto name = "note-" + std::to_string(index) + ".txt";
        write_all(tree / name, bytes_from_string(text));
        write_all(tree / "copy" / name, bytes_from_string(text));
        tree_bytes += text.size();
    }
    axiom::CompressionEstimateOptions tree_options;
    axiom::apply_compression_level(tree_options.compression, 5);
    tree_options.time_budget = std::chrono::seconds(20);
    const auto tree_estimate = axiom::estimate_compression({tree}, tree_options);
    AXIOM_CHECK(tree_estimate.source_bytes == tree_bytes * 2);
    AXIOM_CHECK(tree_estimate.duplicate_bytes == tree_bytes);
    AXIOM_CHECK(tree_estimate.sampled_bytes == tree_bytes);
    AXIOM_CHECK(tree_estimate.sample_coverage == 1.0);
    AXIOM_CHECK(tree_estimate.estimated_margin_fraction > 0.0);
    AXIOM_CHECK(tree_estimate.estimated_margin_fraction < 0.25);
    const auto tree_archive = root / "estimate-tree.axar";
    axiom::create_archive({tree}, tree_archive, tree_options.compression);
    const std::uint64_t tree_archive_size = fs::file_size(tree_archive);
    // Directory metadata dominates an archive this small and differs by
    // platform, so the size bound stays loose; the counts above are exact.
    AXIOM_CHECK(tree_estimate.estimated_archive_bytes * 3 >= tree_archive_size * 2);
    AXIOM_CHECK(tree_estimate.estimated_archive_bytes * 2 <= tree_archive_size * 3);

    auto zip = repeated;
    zip.format = axiom::ArchiveFormat::zip;
    zip.volume_size = 64u << 10;
    const auto zip_estimate = axiom::estimate_compression({src}, zip);
    AXIOM_CHECK(zip_estimate.format == axiom::ArchiveFormat::zip);
    AXIOM_CHECK(zip_estimate.estimated_archive_bytes > 0);
    AXIOM_CHECK(zip_estimate.volume_count > 0);
    AXIOM_CHECK(zip_estimate.final_volume_bytes > 0);
    const auto actual_zip = root / "estimate-actual.zip";
    const auto* zip_provider = axiom::archive_provider_for_path(actual_zip);
    AXIOM_CHECK(zip_provider != nullptr);
    zip_provider->create({src}, actual_zip, actual_options);
    const std::uint64_t actual_zip_size = fs::file_size(actual_zip);
    AXIOM_CHECK(zip_estimate.estimated_archive_bytes <= actual_zip_size * 2);
    AXIOM_CHECK(actual_zip_size <= zip_estimate.estimated_archive_bytes * 2);

    const auto missing = axiom::estimate_compression({root / "missing"}, repeated);
    AXIOM_CHECK(missing.source_bytes == 0);
    AXIOM_CHECK(missing.confidence == axiom::EstimateConfidence::low);
    AXIOM_CHECK(missing.warnings.size() == 1);

    auto cancelled = repeated;
    cancelled.compression.operation = std::make_shared<axiom::OperationControl>();
    cancelled.compression.operation->request_cancel();
    expect_throws([&] { (void)axiom::estimate_compression({src}, cancelled); });

    auto cancelled_live = repeated;
    cancelled_live.compression.operation = std::make_shared<axiom::OperationControl>();
    cancelled_live.progress_callback = [operation = cancelled_live.compression.operation](
        const axiom::CompressionEstimateSnapshot&) {
        operation->request_cancel();
    };
    expect_throws([&] { (void)axiom::estimate_compression({src}, cancelled_live); });

    std::error_code error;
    fs::remove_all(root, error);
}

#if defined(_WIN32)
// Windows file attributes and full-precision timestamps must survive a round-trip.
void test_windows_metadata() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto file = src / "ro.txt";
    write_all(file, bytes_from_string("read-only hidden content"));

    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
    SYSTEMTIME system_time{};
    system_time.wYear = 2021;
    system_time.wMonth = 6;
    system_time.wDay = 15;
    system_time.wHour = 12;
    FILETIME write_time{};
    SystemTimeToFileTime(&system_time, &write_time);
    {
        const HANDLE handle = CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
        AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
        SetFileTime(handle, nullptr, nullptr, &write_time);
        CloseHandle(handle);
    }
    FILETIME creation_time{};
    {
        // A creation time distinct from the write time, so restoring them
        // through the staging handle cannot pass by mixing them up.
        SYSTEMTIME created{};
        created.wYear = 2019;
        created.wMonth = 3;
        created.wDay = 2;
        created.wHour = 8;
        created.wMilliseconds = 250;
        SystemTimeToFileTime(&created, &creation_time);
        const HANDLE handle = CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
        AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
        SetFileTime(handle, &creation_time, nullptr, nullptr);
        CloseHandle(handle);
    }

    const auto archive = root / "meta.axar";
    axiom::create_archive({src}, archive, {});
    const auto archive_bytes = read_all(archive);
    AXIOM_CHECK(archive_bytes.size() >= 16);
    AXIOM_CHECK((archive_bytes[10] & 0x08u) != 0);  // AXAR v5 extended metadata flag
    const auto listed = axiom::list_archive(archive);
    const auto listed_file = std::find_if(
        listed.begin(), listed.end(), [](const auto& entry) {
            return entry.path == "src/ro.txt";
        });
    AXIOM_CHECK(listed_file != listed.end());
    AXIOM_CHECK(listed_file->has_security_descriptor);
    AXIOM_CHECK(!listed_file->security_descriptor.empty());
    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});

    const auto extracted = dest / "src" / "ro.txt";
    WIN32_FILE_ATTRIBUTE_DATA data{};
    AXIOM_CHECK(GetFileAttributesExW(extracted.c_str(), GetFileExInfoStandard, &data));
    AXIOM_CHECK((data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0);
    AXIOM_CHECK((data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0);
    AXIOM_CHECK(data.ftLastWriteTime.dwLowDateTime == write_time.dwLowDateTime &&
                data.ftLastWriteTime.dwHighDateTime == write_time.dwHighDateTime);
    AXIOM_CHECK(data.ftCreationTime.dwLowDateTime == creation_time.dwLowDateTime &&
                data.ftCreationTime.dwHighDateTime == creation_time.dwHighDateTime);

    // Extracting again over the now read-only file: replacing it by handle is
    // refused, and the by-name path must still put the file and its metadata
    // in place.
    axiom::ExtractOptions overwrite;
    overwrite.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
    overwrite.operation = std::make_shared<axiom::OperationControl>();
    axiom::extract_archive(archive, dest, overwrite);
    AXIOM_CHECK(read_all(extracted) == bytes_from_string("read-only hidden content"));
    data = {};
    AXIOM_CHECK(GetFileAttributesExW(extracted.c_str(), GetFileExInfoStandard, &data));
    AXIOM_CHECK((data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0);
    AXIOM_CHECK(data.ftLastWriteTime.dwLowDateTime == write_time.dwLowDateTime &&
                data.ftLastWriteTime.dwHighDateTime == write_time.dwHighDateTime);
    AXIOM_CHECK(overwrite.operation->warnings().empty());
    std::size_t staging_leftovers = 0;
    for (const auto& item : fs::directory_iterator(dest / "src")) {
        if (item.path().extension() == ".axtmp") ++staging_leftovers;
    }
    AXIOM_CHECK(staging_leftovers == 0);

    // Clear read-only so the temp tree can be removed.
    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL);
    SetFileAttributesW(extracted.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// NTFS alternate data streams (e.g. the Zone.Identifier mark-of-the-web) must be
// captured and recreated on extract.
void test_archive_ads() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto file = src / "host.txt";
    write_all(file, bytes_from_string("primary content stream"));

    const std::string ads_data = "[ZoneTransfer]\r\nZoneId=3\r\n";
    auto write_stream = [](const std::wstring& path, const std::string& data) {
        const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
        DWORD wrote = 0;
        WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr);
        CloseHandle(handle);
    };
    auto read_stream = [](const std::wstring& path) {
        const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return std::string("<missing>");
        }
        char buffer[256];
        DWORD got = 0;
        ReadFile(handle, buffer, sizeof(buffer), &got, nullptr);
        CloseHandle(handle);
        return std::string(buffer, got);
    };

    write_stream(file.wstring() + L":Zone.Identifier", ads_data);

    const auto archive = root / "ads.axar";
    axiom::create_archive({src}, archive, {});
    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});

    const auto extracted = dest / "src" / "host.txt";
    AXIOM_CHECK(read_all(extracted) == bytes_from_string("primary content stream"));
    AXIOM_CHECK(read_stream(extracted.wstring() + L":Zone.Identifier") == ads_data);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Sparse files must retain their logical bytes and, when the destination
// filesystem supports it, their unallocated holes across an AXAR v5 round-trip.
void test_archive_sparse_files() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto file = src / "sparse.bin";
    constexpr std::uint64_t logical_size = 8u << 20;
    constexpr std::uint64_t first_offset = 512u << 10;
    constexpr std::uint64_t second_offset = 6u << 20;
    const std::vector<std::uint8_t> first_data(64u << 10, 0xA5);
    const std::vector<std::uint8_t> second_data(96u << 10, 0x3C);

    const HANDLE handle = CreateFileW(
        file.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    AXIOM_CHECK(handle != INVALID_HANDLE_VALUE);
    DWORD returned = 0;
    if (!DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0,
                         &returned, nullptr)) {
        CloseHandle(handle);
        std::error_code ec;
        fs::remove_all(root, ec);
        return;  // The test volume does not expose sparse-file controls.
    }
    LARGE_INTEGER end{};
    end.QuadPart = logical_size;
    AXIOM_CHECK(SetFilePointerEx(handle, end, nullptr, FILE_BEGIN));
    AXIOM_CHECK(SetEndOfFile(handle));
    auto write_at = [&](std::uint64_t offset, const std::vector<std::uint8_t>& data) {
        LARGE_INTEGER position{};
        position.QuadPart = offset;
        AXIOM_CHECK(SetFilePointerEx(handle, position, nullptr, FILE_BEGIN));
        DWORD wrote = 0;
        AXIOM_CHECK(WriteFile(handle, data.data(), static_cast<DWORD>(data.size()),
                              &wrote, nullptr));
        AXIOM_CHECK(wrote == data.size());
    };
    write_at(first_offset, first_data);
    write_at(second_offset, second_data);
    CloseHandle(handle);

    const auto all_hole_file = src / "all-hole.bin";
    const HANDLE all_hole_handle = CreateFileW(
        all_hole_file.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    AXIOM_CHECK(all_hole_handle != INVALID_HANDLE_VALUE);
    AXIOM_CHECK(DeviceIoControl(all_hole_handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0,
                                &returned, nullptr));
    LARGE_INTEGER all_hole_end{};
    all_hole_end.QuadPart = logical_size;
    AXIOM_CHECK(SetFilePointerEx(all_hole_handle, all_hole_end, nullptr, FILE_BEGIN));
    AXIOM_CHECK(SetEndOfFile(all_hole_handle));
    CloseHandle(all_hole_handle);

    const DWORD source_attributes = GetFileAttributesW(file.c_str());
    AXIOM_CHECK((source_attributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0);

    const auto archive = root / "sparse.axar";
    axiom::create_archive({src}, archive, {});
    const auto archive_bytes = read_all(archive);
    AXIOM_CHECK(archive_bytes.size() >= 10);
    AXIOM_CHECK(archive_bytes[8] == 5 && archive_bytes[9] == 0);
    const auto archive_flags = static_cast<std::uint16_t>(archive_bytes[10]) |
        (static_cast<std::uint16_t>(archive_bytes[11]) << 8);
    AXIOM_CHECK((archive_flags & 0x0002u) != 0);

    const auto listed = axiom::list_archive(archive);
    const auto found = std::find_if(listed.begin(), listed.end(), [](const auto& entry) {
        return entry.path == "src/sparse.bin";
    });
    AXIOM_CHECK(found != listed.end());
    AXIOM_CHECK(found->is_sparse);
    AXIOM_CHECK(!found->sparse_extents.empty());
    const auto all_hole_listed = std::find_if(listed.begin(), listed.end(), [](const auto& entry) {
        return entry.path == "src/all-hole.bin";
    });
    AXIOM_CHECK(all_hole_listed != listed.end());
    AXIOM_CHECK(all_hole_listed->is_sparse);
    AXIOM_CHECK(all_hole_listed->sparse_extents.empty());
    AXIOM_CHECK(axiom::archive_capture_report(archive).complete);
    axiom::test_archive(archive);

    axiom::ExtractOptions extract_options;
    extract_options.strict_metadata = true;
    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, extract_options);
    const auto extracted = dest / "src" / "sparse.bin";
    const auto restored = read_all(extracted);
    AXIOM_CHECK(restored.size() == logical_size);
    AXIOM_CHECK(restored[first_offset] == first_data.front());
    AXIOM_CHECK(restored[second_offset] == second_data.front());
    const auto extracted_attributes = GetFileAttributesW(extracted.c_str());
    AXIOM_CHECK((extracted_attributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0);
    const auto restored_map = axiom::core::capture_sparse_file(extracted, logical_size);
    AXIOM_CHECK(restored_map.map.has_value());

    const auto extracted_all_hole = dest / "src" / "all-hole.bin";
    const auto restored_all_hole = read_all(extracted_all_hole);
    AXIOM_CHECK(restored_all_hole.size() == logical_size);
    AXIOM_CHECK(std::all_of(restored_all_hole.begin(), restored_all_hole.end(),
                            [](std::uint8_t byte) { return byte == 0; }));
    const auto all_hole_attributes = GetFileAttributesW(extracted_all_hole.c_str());
    AXIOM_CHECK((all_hole_attributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0);
    const auto restored_all_hole_map =
        axiom::core::capture_sparse_file(extracted_all_hole, logical_size);
    AXIOM_CHECK(restored_all_hole_map.map.has_value());
    // A Windows volume may retain a small allocation after zeroing an
    // all-hole sparse file. The logical zero content and sparse map presence
    // are the portable contract; the source/archive map above still verifies
    // that the all-hole allocation map was captured and serialized exactly.

    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

#if !defined(_WIN32) && (defined(__linux__) || defined(__APPLE__))
void test_archive_xattrs() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    const auto file = src / "xattr.txt";
    write_all(file, bytes_from_string("xattr content"));
    const std::string value = "axiom-xattr-value";
#if defined(__APPLE__)
    const int set_result = ::setxattr(file.c_str(), "user.axiom.test", value.data(),
                                      value.size(), 0, 0);
#else
    const int set_result = ::setxattr(file.c_str(), "user.axiom.test", value.data(),
                                      value.size(), 0);
#endif
    if (set_result != 0 && (errno == ENOTSUP || errno == EOPNOTSUPP || errno == EPERM)) {
        std::error_code ec;
        fs::remove_all(root, ec);
        return;  // The test filesystem does not expose writable xattrs.
    }
    AXIOM_CHECK(set_result == 0);

    const auto archive = root / "xattr.axar";
    axiom::create_archive({src}, archive, {});
    const auto listed = axiom::list_archive(archive);
    const auto listed_file = std::find_if(
        listed.begin(), listed.end(), [](const auto& entry) {
            return entry.path == "src/xattr.txt";
        });
    AXIOM_CHECK(listed_file != listed.end());
    const auto attribute = std::find_if(
        listed_file->xattrs.begin(), listed_file->xattrs.end(),
        [](const auto& item) { return item.name == "user.axiom.test"; });
    AXIOM_CHECK(attribute != listed_file->xattrs.end());
    AXIOM_CHECK(std::string(attribute->data.begin(), attribute->data.end()) == value);

    const auto dest = root / "out";
    axiom::extract_archive(archive, dest, {});
    const auto extracted = dest / "src" / "xattr.txt";
    std::vector<char> restored(value.size());
#if defined(__APPLE__)
    const auto restored_size = ::getxattr(extracted.c_str(), "user.axiom.test",
                                          restored.data(), restored.size(), 0, 0);
#else
    const auto restored_size = ::getxattr(extracted.c_str(), "user.axiom.test",
                                          restored.data(), restored.size());
#endif
    AXIOM_CHECK(restored_size == static_cast<ssize_t>(value.size()));
    AXIOM_CHECK(std::string(restored.begin(), restored.end()) == value);

    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

void test_archive_safety() {
    const auto root = make_temp_dir();
    const auto src = root / "s";
    fs::create_directories(src);
    write_all(src / "AAAA", bytes_from_string("payload contents that are long enough to fill a block a bit"));

    const auto archive = root / "ok.axar";
    axiom::create_archive({src}, archive, {});
    axiom::test_archive(archive);  // sanity: intact archive passes

    const auto good = read_all(archive);
    const auto bad = root / "bad.axar";

    // Truncated archive.
    {
        auto bytes = good;
        bytes.resize(bytes.size() / 2);
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // Corrupted header magic.
    {
        auto bytes = good;
        bytes[0] ^= 0xFFu;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // Corrupted footer magic.
    {
        auto bytes = good;
        bytes.back() ^= 0xFFu;
        write_all(bad, bytes);
        expect_throws([&] { (void)axiom::list_archive(bad); });
    }
    // Path traversal (zip-slip): patch "s/AAAA" -> equal-length "../zzz".
    {
        auto bytes = good;
        const auto at = find_bytes(bytes, "s/AAAA");
        const std::string evil = "../zzz";
        for (std::size_t i = 0; i < evil.size(); ++i) {
            bytes[at + i] = static_cast<std::uint8_t>(evil[i]);
        }
        write_all(bad, bytes);
        expect_throws([&] { axiom::extract_archive(bad, root / "x", {}); });
        AXIOM_CHECK(!fs::exists(root / "zzz"));  // nothing escaped the destination
    }
    // Corrupted block payload must fail integrity (inner CRC / structure).
    {
        auto bytes = good;
        if (bytes.size() > 40) {
            bytes[40] ^= 0xFFu;
        }
        write_all(bad, bytes);
        expect_throws([&] { axiom::test_archive(bad); });
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Safe extraction must refuse to write through a redirecting directory link
// (symlink, or on Windows a junction) sitting in the destination — otherwise a
// pre-existing or archive-planted link could divert files outside the target tree.
// Junctions need no privilege, so this exercises the guard on Windows directly.
void test_extract_link_safety() {
    const auto root = make_temp_dir();
    fs::create_directories(root / "src" / "sub");
    write_all(root / "src" / "sub" / "f.txt", bytes_from_string("must stay inside the destination"));
    const auto archive = root / "a.axar";
    axiom::create_archive({root / "src"}, archive, {});

    const auto dest = root / "out";
    const auto outside = root / "outside";
    fs::create_directories(dest / "src");
    fs::create_directories(outside);

    // Plant a redirecting link where the archive expects a real directory.
    const auto link = dest / "src" / "sub";
    bool linked = false;
#if defined(_WIN32)
    const std::string cmd =
        "cmd /c mklink /J \"" + link.string() + "\" \"" + outside.string() + "\" >nul 2>&1";
    linked = std::system(cmd.c_str()) == 0;
#else
    std::error_code lec;
    fs::create_directory_symlink(outside, link, lec);
    linked = !lec;
#endif
    std::error_code ec;
    if (!linked) {  // platform/filesystem won't make the link; nothing to test
        fs::remove_all(root, ec);
        return;
    }

    // Extraction must refuse rather than follow the link out of the destination.
    expect_throws([&] { axiom::extract_archive(archive, dest, {}); });
    AXIOM_CHECK(!fs::exists(outside / "f.txt"));  // nothing escaped through the link

    fs::remove(link, ec);  // drop the junction before cleaning the tree
    fs::remove_all(root, ec);
}

// ---- hostile AXAR directories ----------------------------------------------
//
// An unencrypted AXAR directory is a block table, an entry count, the
// length-prefixed entry records and a trailing extras area, followed by a 24-byte
// footer {directory offset, directory size, magic}. HostileDirectory takes a
// genuine archive, keeps its blocks (so every checksum still verifies) and lets a
// test replace the entry list with records of its own choosing, which is what an
// archive author with bad intentions would do. The extraction tests below use it
// to build layouts the ordinary writer never produces.

struct HostileEntry {
    std::uint8_t type = 0;  // 0 file, 1 directory, 2 symlink, 3 hard link
    std::string path;
    std::string target;  // symlink / hard link target, stored verbatim
    std::uint64_t size = 0;  // file: its byte range inside the blocks
    std::uint64_t first_block = 0;
    std::uint64_t offset = 0;
    std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> extras;  // TLV records
};

void hostile_put_vint(std::vector<std::uint8_t>& out, std::uint64_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<std::uint8_t>(value | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

std::uint64_t hostile_get_vint(const std::vector<std::uint8_t>& in, std::size_t& at) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        AXIOM_CHECK(at < in.size());
        const auto byte = in[at++];
        value |= static_cast<std::uint64_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
    }
    AXIOM_CHECK(false);
    return 0;
}

std::string hostile_get_string(const std::vector<std::uint8_t>& in, std::size_t& at) {
    const auto length = static_cast<std::size_t>(hostile_get_vint(in, at));
    AXIOM_CHECK(at + length <= in.size());
    std::string text(reinterpret_cast<const char*>(in.data() + at), length);
    at += length;
    return text;
}

void hostile_put_string(std::vector<std::uint8_t>& out, const std::string& text) {
    hostile_put_vint(out, text.size());
    out.insert(out.end(), text.begin(), text.end());
}

constexpr std::uint8_t kHostileFile = 0;
constexpr std::uint8_t kHostileSymlink = 2;
constexpr std::uint8_t kHostileHardlink = 3;
#if !defined(_WIN32)
constexpr std::uint64_t kHostileExtraPosix = 7;
#endif
#if defined(__linux__)
constexpr std::uint64_t kHostileExtraXattr = 10;
#endif

class HostileDirectory {
public:
    explicit HostileDirectory(const fs::path& archive) : image_(read_all(archive)) {
        constexpr std::size_t kFooterSize = 24;
        AXIOM_CHECK(image_.size() > kFooterSize);
        const auto footer = image_.size() - kFooterSize;
        directory_offset_ = static_cast<std::size_t>(test_read_le64(image_, footer));
        const auto directory_size = static_cast<std::size_t>(test_read_le64(image_, footer + 8));
        magic_.assign(image_.end() - 8, image_.end());
        AXIOM_CHECK(directory_offset_ + directory_size == footer);
        const std::vector<std::uint8_t> directory(image_.begin() + directory_offset_,
                                                  image_.begin() + footer);
        std::size_t at = 0;
        const auto block_count = hostile_get_vint(directory, at);
        for (std::uint64_t block = 0; block < block_count; ++block) {
            for (int field = 0; field < 3; ++field) {
                (void)hostile_get_vint(directory, at);
            }
            at += static_cast<std::size_t>(hostile_get_vint(directory, at));
            AXIOM_CHECK(at <= directory.size());
        }
        blocks_.assign(directory.begin(), directory.begin() + at);
        const auto entry_count = hostile_get_vint(directory, at);
        for (std::uint64_t i = 0; i < entry_count; ++i) {
            const auto length = static_cast<std::size_t>(hostile_get_vint(directory, at));
            const auto end = at + length;
            AXIOM_CHECK(end <= directory.size());
            HostileEntry entry;
            entry.type = static_cast<std::uint8_t>(hostile_get_vint(directory, at));
            entry.path = hostile_get_string(directory, at);
            if (entry.type == kHostileFile) {
                entry.size = hostile_get_vint(directory, at);
                entry.first_block = hostile_get_vint(directory, at);
                entry.offset = hostile_get_vint(directory, at);
            } else if (entry.type == kHostileSymlink || entry.type == kHostileHardlink) {
                entry.target = hostile_get_string(directory, at);
            }
            while (at < end) {
                const auto record = hostile_get_vint(directory, at);
                const auto payload_size = static_cast<std::size_t>(hostile_get_vint(directory, at));
                AXIOM_CHECK(at + payload_size <= end);
                entry.extras.emplace_back(
                    record, std::vector<std::uint8_t>(directory.begin() + at,
                                                      directory.begin() + at + payload_size));
                at += payload_size;
            }
            if (entry.type == kHostileFile && !has_template_) {
                template_ = entry;
                has_template_ = true;
            }
            entries_.push_back(std::move(entry));
        }
        tail_.assign(directory.begin() + at, directory.end());
    }

    std::vector<HostileEntry>& entries() { return entries_; }

    // The archive-level extra records that follow the entries: a vint count, then
    // vint type, vint length and payload for each.
    std::vector<std::uint8_t>& tail() { return tail_; }

    // The archive's first genuine file entry (kept even after entries() is
    // replaced): its data range and checksums, to be reused under another name.
    HostileEntry file_like(const std::string& path) const {
        AXIOM_CHECK(has_template_);
        HostileEntry copy = template_;
        copy.path = path;
        // Keep mtime (1), CRC-32 (2), BLAKE3 (3) and chunk references (12); drop
        // recorded modes and the like.
        std::erase_if(copy.extras, [](const auto& extra) {
            return extra.first > 3 && extra.first != 12;
        });
        return copy;
    }

    void write(const fs::path& path) const {
        std::vector<std::uint8_t> directory = blocks_;
        hostile_put_vint(directory, entries_.size());
        for (const auto& entry : entries_) {
            std::vector<std::uint8_t> body;
            hostile_put_vint(body, entry.type);
            hostile_put_string(body, entry.path);
            if (entry.type == kHostileFile) {
                hostile_put_vint(body, entry.size);
                hostile_put_vint(body, entry.first_block);
                hostile_put_vint(body, entry.offset);
            } else if (entry.type == kHostileSymlink || entry.type == kHostileHardlink) {
                hostile_put_string(body, entry.target);
            }
            for (const auto& [record, payload] : entry.extras) {
                hostile_put_vint(body, record);
                hostile_put_vint(body, payload.size());
                body.insert(body.end(), payload.begin(), payload.end());
            }
            hostile_put_vint(directory, body.size());
            directory.insert(directory.end(), body.begin(), body.end());
        }
        directory.insert(directory.end(), tail_.begin(), tail_.end());

        std::vector<std::uint8_t> image(image_.begin(), image_.begin() + directory_offset_);
        image.insert(image.end(), directory.begin(), directory.end());
        for (const std::uint64_t value : {static_cast<std::uint64_t>(directory_offset_),
                                          static_cast<std::uint64_t>(directory.size())}) {
            for (unsigned index = 0; index < 8; ++index) {
                image.push_back(static_cast<std::uint8_t>(value >> (index * 8)));
            }
        }
        image.insert(image.end(), magic_.begin(), magic_.end());
        write_all(path, image);
    }

private:
    std::vector<std::uint8_t> image_;
    std::size_t directory_offset_ = 0;
    std::vector<std::uint8_t> magic_;
    std::vector<std::uint8_t> blocks_;
    std::vector<HostileEntry> entries_;
    std::vector<std::uint8_t> tail_;
    HostileEntry template_;
    bool has_template_ = false;
};

#if !defined(_WIN32)
HostileEntry hostile_symlink(const std::string& path, const std::string& target) {
    HostileEntry entry;
    entry.type = kHostileSymlink;
    entry.path = path;
    entry.target = target;
    return entry;
}
#endif

HostileEntry hostile_hardlink(const std::string& path, const std::string& target) {
    HostileEntry entry;
    entry.type = kHostileHardlink;
    entry.path = path;
    entry.target = target;
    return entry;
}

HostileEntry hostile_directory_entry(const std::string& path) {
    HostileEntry entry;
    entry.type = 1;
    entry.path = path;
    return entry;
}

void hostile_add_ads(HostileEntry& entry, const std::string& name, const std::string& data) {
    std::vector<std::uint8_t> payload;
    hostile_put_string(payload, name);
    payload.insert(payload.end(), data.begin(), data.end());
    entry.extras.emplace_back(6, std::move(payload));
}

#if !defined(_WIN32)
void hostile_set_posix(HostileEntry& entry, std::uint32_t mode, std::uint32_t uid,
                       std::uint32_t gid) {
    std::vector<std::uint8_t> payload;
    for (const std::uint32_t value : {mode, uid, gid}) {
        for (unsigned index = 0; index < 4; ++index) {
            payload.push_back(static_cast<std::uint8_t>(value >> (index * 8)));
        }
    }
    entry.extras.emplace_back(kHostileExtraPosix, std::move(payload));
}
#endif

#if defined(__linux__)
void hostile_add_xattr(HostileEntry& entry, const std::string& name, const std::string& value) {
    std::vector<std::uint8_t> payload;
    hostile_put_string(payload, name);
    payload.insert(payload.end(), value.begin(), value.end());
    entry.extras.emplace_back(kHostileExtraXattr, std::move(payload));
}
#endif

const std::string kHostilePayload =
    "bytes the archive wants written inside the destination, and only there";

// A genuine one-file archive whose blocks the hostile archives below reuse.
fs::path make_hostile_base(const fs::path& root) {
    const auto src = root / "base";
    fs::create_directories(src);
    write_all(src / "data.txt", bytes_from_string(kHostilePayload));
    const auto archive = root / "base.axar";
    axiom::create_archive({src}, archive, {});
    return archive;
}

#if !defined(_WIN32)

std::size_t count_regular_files_named(const fs::path& directory, std::string_view suffix) {
    std::size_t count = 0;
    for (const auto& item : fs::recursive_directory_iterator(directory)) {
        const auto name = item.path().filename().string();
        if (item.symlink_status().type() == fs::file_type::regular &&
            name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            ++count;
        }
    }
    return count;
}

// A symlink entry planted at the name an extractor would stage the next file
// under must not capture that file's bytes: the file belongs to the destination,
// the link's target is outside it.
void test_extract_staging_name_plant() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    const auto outside = root / "outside";
    fs::create_directories(outside);
    const std::string original = "content that must survive extraction";
    write_all(outside / "victim", bytes_from_string(original));

    HostileDirectory hostile(base);
    hostile.entries() = {
        hostile_symlink("foo.axtmp", "../outside/victim"),
        hostile.file_like("foo"),
        hostile_symlink("bar.axtmp", "../outside/created"),
        hostile.file_like("bar"),
    };
    const auto evil = root / "evil.axar";
    hostile.write(evil);

    const auto dest = root / "dest";
    axiom::extract_archive(evil, dest, {});

    AXIOM_CHECK(read_all(outside / "victim") == bytes_from_string(original));
    AXIOM_CHECK(!fs::exists(outside / "created"));
    AXIOM_CHECK(read_all(dest / "foo") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(read_all(dest / "bar") == bytes_from_string(kHostilePayload));
    // The archive's own links are still created, as links.
    AXIOM_CHECK(fs::is_symlink(dest / "foo.axtmp"));
    AXIOM_CHECK(fs::is_symlink(dest / "bar.axtmp"));
    AXIOM_CHECK(count_regular_files_named(dest, ".axtmp") == 0);  // no staging leftovers

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A symlink entry and later entries beneath the same path must not combine into a
// write through the link.
void test_extract_link_then_child_stays_inside() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    const auto outside = root / "outside";
    fs::create_directories(outside);

    HostileDirectory hostile(base);
    hostile.entries() = {
        hostile_symlink("d", "../outside"),
        hostile.file_like("d/x"),
    };
    const auto evil = root / "evil.axar";
    hostile.write(evil);

    const auto fail_dest = root / "dest-fail";
    expect_throws([&] { axiom::extract_archive(evil, fail_dest, {}); });
    AXIOM_CHECK(fs::is_empty(outside));

    axiom::ExtractOptions skip;
    skip.overwrite = axiom::ExtractOptions::Overwrite::skip;
    const auto skip_dest = root / "dest-skip";
    axiom::extract_archive(evil, skip_dest, skip);
    AXIOM_CHECK(fs::is_empty(outside));
    AXIOM_CHECK(read_all(skip_dest / "d" / "x") == bytes_from_string(kHostilePayload));

    axiom::ExtractOptions overwrite;
    overwrite.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
    const auto overwrite_dest = root / "dest-overwrite";
    axiom::extract_archive(evil, overwrite_dest, overwrite);
    AXIOM_CHECK(fs::is_empty(outside));
    AXIOM_CHECK(read_all(overwrite_dest / "d" / "x") == bytes_from_string(kHostilePayload));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Whether a restore step may chmod an entry must depend on what is on disk, not
// on the mode the archive claims for it.
void test_extract_symlink_with_forged_mode() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    const auto outside = root / "outside";
    fs::create_directories(outside);
    const auto victim = outside / "victim";
    write_all(victim, bytes_from_string("victim"));
    fs::permissions(victim, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);

    HostileDirectory hostile(base);
    auto link = hostile_symlink("lnk", "../outside/victim");
    // A regular file's mode (S_IFREG | 0777) on an entry that is a symlink.
    hostile_set_posix(link, 0100777u, static_cast<std::uint32_t>(::geteuid()),
                      static_cast<std::uint32_t>(::getegid()));
    hostile.entries() = {std::move(link)};
    const auto evil = root / "evil.axar";
    hostile.write(evil);

    const auto dest = root / "dest";
    axiom::extract_archive(evil, dest, {});

    AXIOM_CHECK(fs::is_symlink(dest / "lnk"));
    AXIOM_CHECK(fs::status(victim).permissions() ==
                (fs::perms::owner_read | fs::perms::owner_write));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A directory entry whose path is already taken by a file must not leave that file
// re-permissioned with the directory's recorded mode.
void test_extract_directory_over_file_keeps_file_mode() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    HostileDirectory hostile(base);
    HostileEntry dir;
    dir.type = 1;
    dir.path = "thing";
    hostile_set_posix(dir, 040777u, static_cast<std::uint32_t>(::geteuid()),
                      static_cast<std::uint32_t>(::getegid()));
    hostile.entries() = {dir};
    const auto evil = root / "evil.axar";
    hostile.write(evil);

    const auto dest = root / "dest";
    fs::create_directories(dest);
    write_all(dest / "thing", bytes_from_string("a file in the way"));
    fs::permissions(dest / "thing", fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
    axiom::extract_archive(evil, dest, {});
    AXIOM_CHECK(fs::is_regular_file(dest / "thing"));
    AXIOM_CHECK(fs::status(dest / "thing").permissions() ==
                (fs::perms::owner_read | fs::perms::owner_write));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A link already sitting at a file's target counts as an existing entry for the
// overwrite policy, even when it dangles, and is never written through.
void test_extract_existing_link_target() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    HostileDirectory hostile(base);
    hostile.entries() = {hostile.file_like("foo")};
    const auto archive = root / "one.axar";
    hostile.write(archive);

    const auto outside = root / "outside";
    fs::create_directories(outside);

    const auto dest = root / "dest";
    fs::create_directories(dest);
    fs::create_symlink("../outside/not-there", dest / "foo");

    expect_throws([&] { axiom::extract_archive(archive, dest, {}); });
    AXIOM_CHECK(fs::is_symlink(dest / "foo"));

    axiom::ExtractOptions skip;
    skip.overwrite = axiom::ExtractOptions::Overwrite::skip;
    axiom::extract_archive(archive, dest, skip);
    AXIOM_CHECK(fs::is_symlink(dest / "foo"));
    AXIOM_CHECK(!fs::exists(outside / "not-there"));

    axiom::ExtractOptions overwrite;
    overwrite.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
    axiom::extract_archive(archive, dest, overwrite);
    AXIOM_CHECK(fs::is_regular_file(fs::symlink_status(dest / "foo")));
    AXIOM_CHECK(read_all(dest / "foo") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(!fs::exists(outside / "not-there"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// The ZIP extractor stages files the same way and must not follow a link that is
// already sitting at the staging name.
void test_zip_extract_ignores_planted_link() {
    const auto root = make_temp_dir();
    const auto zip_path = root / "plain.zip";
    {
        mz_zip_archive zip{};
        mz_zip_zero_struct(&zip);
        AXIOM_CHECK(mz_zip_writer_init_file(&zip, zip_path.string().c_str(), 0));
        AXIOM_CHECK(mz_zip_writer_add_mem(&zip, "foo", kHostilePayload.data(),
                                          kHostilePayload.size(), MZ_BEST_COMPRESSION));
        AXIOM_CHECK(mz_zip_writer_finalize_archive(&zip));
        AXIOM_CHECK(mz_zip_writer_end(&zip));
    }
    const auto outside = root / "outside";
    fs::create_directories(outside);
    const std::string original = "content that must survive extraction";
    write_all(outside / "victim", bytes_from_string(original));
    const auto dest = root / "dest";
    fs::create_directories(dest);
    fs::create_symlink("../outside/victim", dest / "foo.axtmp");

    const auto* provider = axiom::archive_provider_for_path(zip_path);
    AXIOM_CHECK(provider != nullptr);
    provider->extract_all(zip_path, dest, {});

    AXIOM_CHECK(read_all(outside / "victim") == bytes_from_string(original));
    AXIOM_CHECK(fs::is_regular_file(fs::symlink_status(dest / "foo")));
    AXIOM_CHECK(read_all(dest / "foo") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(fs::is_symlink(dest / "foo.axtmp"));  // left exactly as it was

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A hard link is made only to a file this run wrote. When the canonical file was
// skipped because something already sat at its path, the link gets the archive's
// own bytes rather than becoming another name for whatever was there.
void test_extract_hardlink_to_skipped_canonical() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "a", bytes_from_string(kHostilePayload));
    std::error_code link_error;
    fs::create_hard_link(src / "a", src / "b", link_error);
    if (link_error) {
        std::error_code ec;
        fs::remove_all(root, ec);
        return;  // the test filesystem has no hard links
    }
    const auto archive = root / "links.axar";
    axiom::create_archive({src}, archive, {});
    // Which of the two names holds the bytes is the writer's choice: find it.
    std::string link_path;
    std::string canonical_path;
    for (const auto& entry : axiom::list_archive(archive)) {
        if (entry.is_hardlink) {
            link_path = entry.path;
            canonical_path = entry.link_target;
        }
    }
    AXIOM_CHECK(!link_path.empty() && !canonical_path.empty());

    const auto dest = root / "dest";
    fs::create_directories(dest / "src");
    write_all(dest / canonical_path, bytes_from_string("what was already here"));
    axiom::ExtractOptions skip;
    skip.overwrite = axiom::ExtractOptions::Overwrite::skip;
    axiom::extract_archive(archive, dest, skip);

    AXIOM_CHECK(read_all(dest / canonical_path) == bytes_from_string("what was already here"));
    AXIOM_CHECK(read_all(dest / link_path) == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(fs::hard_link_count(dest / canonical_path) == 1);

    // Without a pre-existing file the pair is still linked, as before.
    const auto fresh = root / "fresh";
    axiom::extract_archive(archive, fresh, {});
    AXIOM_CHECK(read_all(fresh / "src" / "a") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(read_all(fresh / "src" / "b") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(fs::hard_link_count(fresh / "src" / "a") == 2);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A directory entry's recorded time is applied once everything inside it has
// been written. If a link entry for the same path has replaced the directory by
// then, the time must not follow the link to whatever it points at.
void test_extract_directory_replaced_by_link_keeps_target_times() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    constexpr std::time_t kRecorded = 1000000000;  // what the archive says
    constexpr std::time_t kOriginal = 1500000000;  // what the victim has

    auto directory = hostile_directory_entry("d");
    std::vector<std::uint8_t> recorded_mtime;
    for (unsigned index = 0; index < 8; ++index) {
        recorded_mtime.push_back(
            static_cast<std::uint8_t>(static_cast<std::uint64_t>(kRecorded) >> (index * 8)));
    }
    directory.extras.emplace_back(1, std::move(recorded_mtime));
    HostileDirectory hostile(base);
    hostile.entries() = {directory, hostile_symlink("d", "../victim")};
    const auto evil = root / "evil.axar";
    hostile.write(evil);

    const auto victim = root / "victim";
    fs::create_directories(victim);
    const struct timespec original[2] = {{kOriginal, 0}, {kOriginal, 0}};
    AXIOM_CHECK(::utimensat(AT_FDCWD, victim.c_str(), original, 0) == 0);

    const auto dest = root / "dest";
    fs::create_directories(dest);
    axiom::ExtractOptions options;
    options.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
    axiom::extract_archive(evil, dest, options);

    AXIOM_CHECK(fs::is_symlink(dest / "d"));
    struct ::stat after {};
    AXIOM_CHECK(::stat(victim.c_str(), &after) == 0);
    AXIOM_CHECK(after.st_mtime == kOriginal);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Set-user-ID / set-group-ID bits are not restored unless asked for, whoever
// extracts. Directories keep set-group-ID.
void test_extract_withholds_set_id_bits() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src / "shared");
    write_all(src / "prog", bytes_from_string("#!/bin/sh\nexit 0\n"));
    ::chmod((src / "prog").c_str(), 06755);
    ::chmod((src / "shared").c_str(), 02775);
    struct ::stat prog_stat {};
    struct ::stat dir_stat {};
    AXIOM_CHECK(::stat((src / "prog").c_str(), &prog_stat) == 0);
    AXIOM_CHECK(::stat((src / "shared").c_str(), &dir_stat) == 0);
    if ((prog_stat.st_mode & S_ISUID) == 0) {
        std::error_code ec;
        fs::remove_all(root, ec);
        return;  // this filesystem does not keep set-id bits
    }
    const auto archive = root / "setid.axar";
    axiom::create_archive({src}, archive, {});

    const auto plain = root / "plain";
    axiom::extract_archive(archive, plain, {});
    struct ::stat restored {};
    AXIOM_CHECK(::stat((plain / "src" / "prog").c_str(), &restored) == 0);
    AXIOM_CHECK((restored.st_mode & (S_ISUID | S_ISGID)) == 0);
    AXIOM_CHECK((restored.st_mode & 0777) == 0755);
    AXIOM_CHECK(::stat((plain / "src" / "shared").c_str(), &restored) == 0);
    AXIOM_CHECK((restored.st_mode & S_ISUID) == 0);
    AXIOM_CHECK((restored.st_mode & S_ISGID) == (dir_stat.st_mode & S_ISGID));

    axiom::ExtractOptions trusted;
    trusted.restore_privileged_metadata = true;
    const auto full = root / "full";
    axiom::extract_archive(archive, full, trusted);
    AXIOM_CHECK(::stat((full / "src" / "prog").c_str(), &restored) == 0);
    AXIOM_CHECK((restored.st_mode & S_ISUID) != 0);

    std::error_code ec;
    fs::remove_all(root, ec);
}

#if defined(__linux__)
// Extended attributes outside the plain user namespace (file capabilities, MAC
// labels, ACLs) are withheld by default, and the withholding is reported.
void test_extract_withholds_privileged_xattrs() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    HostileDirectory hostile(base);
    auto file = hostile.file_like("tool");
    hostile_add_xattr(file, "security.capability", "not a real capability blob");
    hostile_add_xattr(file, "user.axiom.note", "ordinary");
    hostile.entries() = {std::move(file)};
    const auto archive = root / "xattrs.axar";
    hostile.write(archive);

    const auto message_names = [](const std::shared_ptr<axiom::OperationControl>& operation,
                                  std::string_view text) {
        for (const auto& warning : operation->warnings()) {
            if (warning.message.find(text) != std::string::npos) {
                return warning.message;
            }
        }
        return std::string{};
    };

    axiom::ExtractOptions plain;
    plain.operation = std::make_shared<axiom::OperationControl>();
    axiom::extract_archive(archive, root / "plain", plain);
    const auto withheld = message_names(plain.operation, "privileged extended attributes");
    AXIOM_CHECK(withheld.find("security.capability") != std::string::npos);
    AXIOM_CHECK(withheld.find("user.axiom.note") == std::string::npos);

    axiom::ExtractOptions trusted;
    trusted.restore_privileged_metadata = true;
    trusted.operation = std::make_shared<axiom::OperationControl>();
    axiom::extract_archive(archive, root / "trusted", trusted);
    AXIOM_CHECK(message_names(trusted.operation, "privileged extended attributes").empty());

    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

#endif  // !_WIN32

// What `test` says about an entry list: unreadable structure fails, oddities that
// older writers could produce are reported, and the order of entries is free.
void test_archive_directory_findings() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    HostileDirectory hostile(base);
    const auto evil = root / "evil.axar";

    const auto warnings_of = [&](const fs::path& archive) {
        axiom::DecompressionOptions options;
        options.operation = std::make_shared<axiom::OperationControl>();
        axiom::test_archive(archive, options);
        return options.operation->warnings();
    };

    // A path used twice and an entry beneath a file are readable, and reported.
    hostile.entries() = {hostile.file_like("same"), hostile.file_like("same"),
                         hostile.file_like("plain"), hostile.file_like("plain/inner")};
    hostile.write(evil);
    AXIOM_CHECK(axiom::list_archive(evil).size() == 4);
    const auto odd = warnings_of(evil);
    AXIOM_CHECK(odd.size() == 2);
    AXIOM_CHECK(odd[0].path == "same" &&
                odd[0].message.find("more than one entry") != std::string::npos);
    AXIOM_CHECK(odd[1].path == "plain/inner" &&
                odd[1].message.find("not a directory") != std::string::npos);

    // Directories may be missing from the list; entries may follow in any order.
    hostile.entries() = {hostile_hardlink("link", "target"), hostile.file_like("target"),
                         hostile.file_like("dir/deep/file")};
    hostile.write(evil);
    AXIOM_CHECK(warnings_of(evil).empty());

    // These cannot be restored as stored: the test fails.
    hostile.entries() = {hostile_hardlink("link", "missing")};
    hostile.write(evil);
    expect_throws([&] { (void)warnings_of(evil); });
    hostile.entries() = {hostile_directory_entry("folder"), hostile_hardlink("link", "folder")};
    hostile.write(evil);
    expect_throws([&] { (void)warnings_of(evil); });
    hostile.entries() = {hostile.file_like("../outside")};
    hostile.write(evil);
    expect_throws([&] { (void)warnings_of(evil); });

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Alternate-data-stream names are appended to a file's path on Windows, so a name
// that is not a plain stream name is refused when the directory is read.
void test_archive_rejects_unsafe_ads_names() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    HostileDirectory hostile(base);
    const auto evil = root / "evil.axar";

    const std::vector<std::string> refused = {
        "..\\..\\outside", "dir/outside", "other:stream", std::string("nul\0name", 8)};
    for (const auto& name : refused) {
        auto file = hostile.file_like("f");
        hostile_add_ads(file, name, "payload");
        hostile.entries() = {std::move(file)};
        hostile.write(evil);
        expect_throws([&] { (void)axiom::list_archive(evil); });
    }
    {
        auto file = hostile.file_like("f");
        hostile_add_ads(file, "", "payload");
        hostile.entries() = {std::move(file)};
        hostile.write(evil);
        expect_throws([&] { (void)axiom::list_archive(evil); });
    }
    auto file = hostile.file_like("f");
    hostile_add_ads(file, "Zone.Identifier", "[ZoneTransfer]\r\nZoneId=3\r\n");
    hostile.entries() = {std::move(file)};
    hostile.write(evil);
    AXIOM_CHECK(axiom::list_archive(evil).size() == 1);

    // A NUL would cut a path short wherever it reaches the operating system.
    hostile.entries() = {hostile.file_like(std::string("cut\0short", 9))};
    hostile.write(evil);
    expect_throws([&] { (void)axiom::list_archive(evil); });

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A chunk-addressed directory is checked when it is read. A name that sorts
// between a path and the entries beneath it ("a", "a.txt", "a/b") must not hide
// the file with children.
void test_dedup_directory_rejects_non_directory_parent() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "data.txt", bytes_from_string(kHostilePayload));
    axiom::CompressionOptions options;
    options.enable_content_dedup = true;
    const auto archive = root / "dedup.axar";
    axiom::create_archive({src}, archive, options);

    HostileDirectory hostile(archive);
    const auto evil = root / "evil.axar";
    hostile.entries() = {hostile.file_like("a"), hostile.file_like("a.txt"),
                         hostile.file_like("a/b")};
    hostile.write(evil);
    expect_throws([&] { (void)axiom::list_archive(evil); });

    // The same names are fine when "a" is a directory.
    hostile.entries() = {hostile_directory_entry("a"), hostile.file_like("a.txt"),
                         hostile.file_like("a/b")};
    hostile.write(evil);
    AXIOM_CHECK(axiom::list_archive(evil).size() == 3);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Creating or changing an archive refuses destinations that no extraction could
// restore: one path used twice, or items beneath a file.
void test_creation_rejects_conflicting_destinations() {
    const auto root = make_temp_dir();
    fs::create_directories(root / "A");
    fs::create_directories(root / "B");
    write_all(root / "A" / "readme.txt", bytes_from_string("from A"));
    write_all(root / "B" / "readme.txt", bytes_from_string("from B"));
    const auto archive = root / "dup.axar";

    bool named_the_path = false;
    try {
        axiom::create_archive({root / "A" / "readme.txt", root / "B" / "readme.txt"}, archive, {});
    } catch (const std::invalid_argument& error) {
        named_the_path = std::string(error.what()).find("readme.txt") != std::string::npos;
    }
    AXIOM_CHECK(named_the_path);
    AXIOM_CHECK(!fs::exists(archive));

    axiom::create_archive({root / "A" / "readme.txt"}, archive, {});
    expect_throws([&] {
        axiom::add_to_archive({root / "B" / "readme.txt", root / "B" / "readme.txt"}, archive, {});
    });
    expect_throws([&] {
        axiom::update_archive({root / "B" / "readme.txt", root / "B" / "readme.txt"}, archive, {});
    });
    AXIOM_CHECK(axiom::list_archive(archive).size() == 1);

    // Mapped destinations: the same checks, and the ones against what the archive
    // already holds.
    const auto mapped = [&](const std::vector<axiom::ArchiveInput>& inputs) {
        axiom::add_to_archive(inputs, archive, {});
    };
    expect_throws([&] {
        mapped({{root / "A" / "readme.txt", "x"}, {root / "B" / "readme.txt", "x"}});
    });
    expect_throws([&] {
        mapped({{root / "A" / "readme.txt", "x"}, {root / "B" / "readme.txt", "x/inside"}});
    });
    mapped({{root / "A" / "readme.txt", "folder/child"}});  // no entry for "folder": fine
    expect_throws([&] { mapped({{root / "B" / "readme.txt", "folder"}}); });  // would have children
    mapped({{root / "A" / "readme.txt", "plain"}});
    expect_throws([&] { mapped({{root / "B" / "readme.txt", "plain/inside"}}); });  // beneath a file
    expect_throws([&] { mapped({{root / "B", "plain"}}); });  // a directory over a file
    mapped({{root / "B" / "readme.txt", "folder/other"}});  // beside, not over
    AXIOM_CHECK(axiom::list_archive(archive).size() == 4);
    axiom::test_archive(archive);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A hard link may stand ahead of the file it shares bytes with, as it does after
// an update that replaces that file; extraction must still produce both.
void test_extract_hardlink_before_target() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);
    HostileDirectory hostile(base);
    hostile.entries() = {hostile_hardlink("link", "target"), hostile.file_like("target")};
    const auto evil = root / "evil.axar";
    hostile.write(evil);

    const auto dest = root / "dest";
    axiom::extract_archive(evil, dest, {});
    AXIOM_CHECK(read_all(dest / "target") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(read_all(dest / "link") == bytes_from_string(kHostilePayload));

    // The same result from a selection that names only the link.
    const auto only_link = root / "only-link";
    axiom::extract_entries(evil, {"link"}, only_link, {});
    AXIOM_CHECK(read_all(only_link / "link") == bytes_from_string(kHostilePayload));
    AXIOM_CHECK(!fs::exists(only_link / "target"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

void test_extract_hardlink_after_updating_target() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "a", bytes_from_string("first version"));
    std::error_code link_error;
    fs::create_hard_link(src / "a", src / "b", link_error);
    if (link_error) {
        std::error_code ec;
        fs::remove_all(root, ec);
        return;  // the test filesystem has no hard links
    }
    const auto archive = root / "links.axar";
    axiom::create_archive({src / "a", src / "b"}, archive, {});

    // Replace only the file the link points to.
    write_all(src / "a", bytes_from_string("second version, which is longer"));
    axiom::add_to_archive({src / "a"}, archive, {});
    axiom::test_archive(archive);

    const auto dest = root / "dest";
    axiom::extract_archive(archive, dest, {});
    AXIOM_CHECK(read_all(dest / "a") == bytes_from_string("second version, which is longer"));
    AXIOM_CHECK(read_all(dest / "b") == bytes_from_string("second version, which is longer"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Rewrites the Argon2 cost fields of every password slot in an encryption-v2
// archive (archive-extra type 6): the layout is "AXIOME2\0", u16 version, u16
// options, 16-byte key id, vint slot count, then per slot u32 id, vint algorithm,
// memory, passes, lanes, vint salt length and salt, vint wrapped-key length and key.
void hostile_set_kdf(HostileDirectory& hostile, std::uint64_t mem_blocks, std::uint64_t passes,
                     std::uint64_t lanes) {
    const auto& tail = hostile.tail();
    std::size_t at = 0;
    const auto count = hostile_get_vint(tail, at);
    std::vector<std::uint8_t> rebuilt;
    hostile_put_vint(rebuilt, count);
    bool patched = false;
    for (std::uint64_t record = 0; record < count; ++record) {
        const auto type = hostile_get_vint(tail, at);
        const auto size = static_cast<std::size_t>(hostile_get_vint(tail, at));
        AXIOM_CHECK(at + size <= tail.size());
        std::vector<std::uint8_t> payload(tail.begin() + at, tail.begin() + at + size);
        at += size;
        if (type == 6) {
            std::size_t cursor = 8 + 2 + 2 + 16;
            std::vector<std::uint8_t> body(payload.begin(), payload.begin() + cursor);
            const auto slots = hostile_get_vint(payload, cursor);
            hostile_put_vint(body, slots);
            for (std::uint64_t slot = 0; slot < slots; ++slot) {
                body.insert(body.end(), payload.begin() + cursor, payload.begin() + cursor + 4);
                cursor += 4;
                (void)hostile_get_vint(payload, cursor);  // algorithm kept below
                for (int field = 0; field < 3; ++field) (void)hostile_get_vint(payload, cursor);
                hostile_put_vint(body, 2);  // Argon2id
                hostile_put_vint(body, mem_blocks);
                hostile_put_vint(body, passes);
                hostile_put_vint(body, lanes);
                const auto rest_start = cursor;
                const auto salt_length = static_cast<std::size_t>(hostile_get_vint(payload, cursor));
                cursor += salt_length;
                const auto wrapped_length = static_cast<std::size_t>(hostile_get_vint(payload, cursor));
                cursor += wrapped_length;
                body.insert(body.end(), payload.begin() + rest_start, payload.begin() + cursor);
            }
            AXIOM_CHECK(cursor == payload.size());
            payload = std::move(body);
            patched = true;
        }
        hostile_put_vint(rebuilt, type);
        hostile_put_vint(rebuilt, payload.size());
        rebuilt.insert(rebuilt.end(), payload.begin(), payload.end());
    }
    AXIOM_CHECK(patched);
    hostile.tail() = std::move(rebuilt);
}

// Argon2 cost parameters come from the archive. Values outside the limits are
// refused before any memory is allocated or work is done, including a lane count
// whose "8 blocks per lane" floor wraps around in 32-bit arithmetic.
void test_encryption_kdf_limits() {
    using axiom::core::KdfParams;
    // The limits themselves.
    KdfParams standard;
    AXIOM_CHECK(axiom::core::kdf_parameters_valid(standard));
    const auto with = [](std::uint32_t mem, std::uint32_t passes, std::uint32_t lanes) {
        KdfParams params;
        params.mem_blocks = mem;
        params.passes = passes;
        params.lanes = lanes;
        return params;
    };
    AXIOM_CHECK(axiom::core::kdf_parameters_valid(with(8, 1, 1)));
    AXIOM_CHECK(axiom::core::kdf_parameters_valid(with(128, 64, 16)));
    AXIOM_CHECK(axiom::core::kdf_parameters_valid(with(1u << 21, 1, 1)));
    AXIOM_CHECK(axiom::core::kdf_parameters_valid(with(1u << 16, 32, 1)));
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(7, 1, 1)));                // under 8 blocks
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(15, 1, 2)));               // under 8 per lane
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(64, 1, 0)));
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(64, 0, 1)));
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(64, 1, 17)));              // lane limit
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(64, 1, 1u << 29)));        // 8 * lanes wraps to 0
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(64, 1, 0x20000001u)));     // ... and to 8
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with((1u << 21) + 1, 1, 1)));   // memory limit
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(1024, 65, 1)));            // pass limit
    AXIOM_CHECK(!axiom::core::kdf_parameters_valid(with(1u << 21, 2, 1)));         // work per slot
    {
        auto bad = standard;
        bad.algorithm = 3;
        AXIOM_CHECK(!axiom::core::kdf_parameters_valid(bad));
    }
    expect_throws([&] { (void)axiom::core::derive_key("x", with(64, 1, 1u << 29)); });
    expect_throws([&] { (void)axiom::core::derive_key("x", with(1u << 21, 64, 1)); });

    // Derivation is unchanged: fixed parameters give fixed keys.
    const auto hex = [](const axiom::core::CryptoKey& key) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text;
        for (const auto byte : key) {
            text.push_back(digits[byte >> 4]);
            text.push_back(digits[byte & 15]);
        }
        return text;
    };
    KdfParams first;
    KdfParams second = with(8192, 2, 4);
    for (std::uint8_t i = 0; i < 16; ++i) {
        first.salt[i] = i;
        second.salt[i] = static_cast<std::uint8_t>(0xA0 + i);
    }
    AXIOM_CHECK(hex(axiom::core::derive_key("correct horse battery staple", first)) ==
                "0d1a3c6523c8f06e4e0af9c515aa5b5448cfebd6838f2d52c3d8b6ef8ddc3c2e");
    AXIOM_CHECK(hex(axiom::core::derive_key("p", second)) ==
                "855d8f3540d1fbaed381a961344e276b40412483fb8cf23d636679e6869ba0a5");

    // The same limits applied to what an archive claims.
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "data.txt", bytes_from_string(kHostilePayload));
    axiom::CompressionOptions create;
    create.password = "open sesame";
    const auto archive = root / "locked.axar";
    axiom::create_archive({src}, archive, create);
    axiom::add_archive_password(archive, "open sesame", "second password", {});
    axiom::add_archive_password(archive, "open sesame", "third password", {});

    axiom::ExtractOptions open;
    open.password = "open sesame";
    axiom::extract_archive(archive, root / "control", open);  // unchanged archives open
    AXIOM_CHECK(read_all(root / "control" / "src" / "data.txt") == bytes_from_string(kHostilePayload));

    HostileDirectory hostile(archive);
    const auto evil = root / "evil.axar";
    const auto is_format_error = [&](const fs::path& target) {
        try {
            axiom::extract_archive(target, root / "never", open);
        } catch (const axiom::FormatError&) {
            return true;
        } catch (const std::exception&) {
            return false;
        }
        return false;
    };
    struct Case {
        std::uint64_t mem;
        std::uint64_t passes;
        std::uint64_t lanes;
    };
    for (const Case& bad : {Case{64, 1, 1ull << 29}, Case{1024, 1, 17}, Case{(1ull << 21) + 1, 1, 1},
                            Case{1024, 65, 1}, Case{1ull << 21, 2, 1}, Case{15, 1, 2},
                            Case{64, 1, 0x20000001ull}}) {
        hostile_set_kdf(hostile, bad.mem, bad.passes, bad.lanes);
        hostile.write(evil);
        AXIOM_CHECK(is_format_error(evil));
        AXIOM_CHECK(!fs::exists(root / "never"));
    }

    // Three slots that each ask for the most one slot may are refused together: a
    // wrong password would otherwise have to work through all of them.
    hostile_set_kdf(hostile, 1ull << 21, 1, 1);
    hostile.write(evil);
    AXIOM_CHECK(is_format_error(evil));

    // Parameters that are in range are used, and a key derived under different
    // parameters than the slot was wrapped with is simply the wrong key.
    hostile_set_kdf(hostile, 8192, 2, 2);
    hostile.write(evil);
    AXIOM_CHECK(!is_format_error(evil));
    expect_throws([&] { axiom::extract_archive(evil, root / "never", open); });

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A block's declared size decides how much memory decoding it commits. The caller
// can bound that, for extraction and for testing alike.
void test_extract_block_size_limit() {
    const auto root = make_temp_dir();
    const auto base = make_hostile_base(root);

    const auto refused = [&](const std::function<void()>& run) {
        try {
            run();
        } catch (const axiom::FormatError&) {
            return true;
        } catch (const std::exception&) {
            return false;
        }
        return false;
    };

    axiom::ExtractOptions limited;
    limited.max_block_size = 16;  // the block holds more than this
    AXIOM_CHECK(refused([&] { axiom::extract_archive(base, root / "limited", limited); }));
    AXIOM_CHECK(!fs::exists(root / "limited" / "base" / "data.txt"));
    AXIOM_CHECK(refused([&] { axiom::extract_entries(base, {"base/data.txt"}, root / "partial", limited); }));

    axiom::DecompressionOptions small;
    small.max_output_size = 16;
    AXIOM_CHECK(refused([&] { axiom::test_archive(base, small); }));

    limited.max_block_size = std::uint64_t{1} << 20;
    axiom::extract_archive(base, root / "roomy", limited);
    AXIOM_CHECK(read_all(root / "roomy" / "base" / "data.txt") == bytes_from_string(kHostilePayload));
    axiom::test_archive(base);  // the default limit is the format's own

    std::error_code ec;
    fs::remove_all(root, ec);
}

#if !defined(_WIN32)
// The archive writers build the new archive in a temporary beside the destination
// and rename it into place. A link planted at the name an earlier version used
// (the destination plus ".tmp") must not capture the archive's bytes.
void test_archive_writers_ignore_planted_temporary() {
    const auto root = make_temp_dir();
    const auto src = root / "src";
    fs::create_directories(src);
    write_all(src / "data.txt", bytes_from_string(kHostilePayload));
    const auto outside = root / "outside";
    fs::create_directories(outside);
    const std::string original = "content that must survive";
    write_all(outside / "victim", bytes_from_string(original));

    const auto archive = root / "work" / "planted.axar";
    fs::create_directories(archive.parent_path());
    const auto planted = fs::path(archive).concat(".tmp");
    fs::create_symlink("../outside/victim", planted);

    axiom::create_archive({src}, archive, {});
    axiom::test_archive(archive);
    AXIOM_CHECK(read_all(outside / "victim") == bytes_from_string(original));

    write_all(src / "more.txt", bytes_from_string("added later"));
    axiom::add_to_archive({src / "more.txt"}, archive, {});
    axiom::set_archive_comment(archive, "rewritten");
    axiom::test_archive(archive);
    AXIOM_CHECK(read_all(outside / "victim") == bytes_from_string(original));
    AXIOM_CHECK(fs::is_symlink(planted));  // left exactly as it was

    // Nothing but the archive and the planted link remains beside it.
    std::size_t entries = 0;
    for (const auto& item : fs::directory_iterator(archive.parent_path())) {
        (void)item;
        ++entries;
    }
    AXIOM_CHECK(entries == 2);

    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

// Sibling temporaries carry random names, and replacing an existing file, which
// forces the new contents to disk first, works as before.
void test_replace_file_and_temp_names() {
    const auto root = make_temp_dir();
    std::set<std::string> names;
    for (int i = 0; i < 64; ++i) {
        const auto name = axiom::core::unique_sibling_path(root / "target.bin", L"write")
                              .filename().string();
        AXIOM_CHECK(name.starts_with("target.bin.write."));
        AXIOM_CHECK(name.ends_with(".tmp"));
        AXIOM_CHECK(name.size() == std::string("target.bin.write.").size() + 16 + 4);
        AXIOM_CHECK(names.insert(name).second);
    }

    const auto destination = root / "destination.bin";
    const auto first = axiom::core::unique_sibling_path(destination, L"write");
    write_all(first, bytes_from_string("new file"));
    axiom::core::replace_file(first, destination, "test file");  // nothing to replace
    AXIOM_CHECK(read_all(destination) == bytes_from_string("new file"));
    AXIOM_CHECK(!fs::exists(first));

    const auto second = axiom::core::unique_sibling_path(destination, L"write");
    write_all(second, bytes_from_string("replacement contents"));
    AXIOM_CHECK(!axiom::core::sync_file(second));
    axiom::core::replace_file(second, destination, "test file");  // flushed, then installed
    AXIOM_CHECK(read_all(destination) == bytes_from_string("replacement contents"));
    AXIOM_CHECK(!fs::exists(second));

    AXIOM_CHECK(axiom::core::sync_file(root / "does-not-exist"));  // a real error is reported

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Repair survives the loss of any `parity_shards` shards, so smaller shards mean
// more scattered damage survives: a 10% record on a small archive must not be
// defeated by a handful of single-byte errors.
void test_recovery_survives_scattered_damage() {
    const auto root = make_temp_dir();
    const auto source = root / "payload.bin";
    std::vector<std::uint8_t> payload(3u << 20);
    std::mt19937 random(0x5CA77E4u);
    std::generate(payload.begin(), payload.end(), [&] {
        return static_cast<std::uint8_t>(random() & 0xFFu);
    });
    write_all(source, payload);

    axiom::CompressionOptions options;
    options.recovery_percent = 10;
    options.method = axiom::CompressionMethod::store;  // keep the size predictable
    const auto archive = root / "scattered.axar";
    axiom::create_archive({source}, archive, options);
    const auto info = axiom::archive_recovery_info(archive);
    AXIOM_CHECK(info.present);
    AXIOM_CHECK(info.data_shards + info.parity_shards <= 255);
    AXIOM_CHECK(info.data_shards >= 100);     // many small shards, not three big ones
    AXIOM_CHECK(info.parity_shards >= 10);
    const std::uint64_t shard_size =
        (info.protected_size + info.data_shards - 1) / info.data_shards;
    AXIOM_CHECK(shard_size >= 4096);

    const auto good = read_all(archive);
    const auto damage = [&](std::size_t count) {
        auto bytes = good;
        // One flipped byte in each of `count` different data shards, past the header.
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint64_t shard = 8 + i * 3;
            const std::uint64_t at = shard * shard_size + 17;
            AXIOM_CHECK(at < info.protected_size);
            bytes[static_cast<std::size_t>(at)] ^= 0x5Au;
        }
        write_all(archive, bytes);
    };

    damage(info.parity_shards);  // as many bad shards as there is parity: repairable
    expect_throws([&] { axiom::test_archive(archive); });
    AXIOM_CHECK(axiom::repair_archive(archive));
    axiom::test_archive(archive);
    axiom::extract_archive(archive, root / "repaired");
    AXIOM_CHECK(read_all(root / "repaired" / "payload.bin") == payload);

    write_all(archive, good);
    damage(info.parity_shards + 1);  // one more than the parity covers
    bool repaired = true;
    try {
        repaired = axiom::repair_archive(archive);
    } catch (const std::exception&) {
        repaired = false;
    }
    AXIOM_CHECK(!repaired);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Every Reed-Solomon multiply kernel (scalar tables, SSSE3, AVX2) must produce the
// parity the first implementation did, byte for byte: the recovery data on disk
// depends on it. The expected checksums were computed with that implementation.
void test_reed_solomon_kernels_match_golden() {
    struct Config {
        int data;
        int parity;
        std::size_t length;
        std::uint32_t seed;
        std::uint32_t parity_crc;
    };
    const std::vector<Config> configs = {
        {3, 2, 1000, 1u, 0x32830e1e},   {17, 5, 4097, 2u, 0x89ddaf21},
        {1, 1, 33, 3u, 0xf0fbbf27},     {64, 8, 70001, 4u, 0x5e5b8f9d},
        {231, 24, 6000, 5u, 0xdb50c42b},
    };
    std::size_t kernels_run = 0;
    for (const char* kernel : {"scalar", "ssse3", "avx2", "auto"}) {
        if (!axiom::core::reed_solomon_select_kernel(kernel)) continue;  // not on this CPU
        ++kernels_run;
        for (const auto& config : configs) {
            std::mt19937 random(config.seed);
            std::vector<std::vector<std::uint8_t>> data(
                static_cast<std::size_t>(config.data), std::vector<std::uint8_t>(config.length));
            for (auto& shard : data) {
                for (auto& byte : shard) byte = static_cast<std::uint8_t>(random());
            }
            std::vector<std::vector<std::uint8_t>> parity(
                static_cast<std::size_t>(config.parity), std::vector<std::uint8_t>(config.length));
            std::vector<std::span<const std::uint8_t>> data_spans(data.begin(), data.end());
            std::vector<std::span<std::uint8_t>> parity_spans(parity.begin(), parity.end());
            const axiom::core::ReedSolomon codec(config.data, config.parity);
            std::size_t last_progress = 0;
            codec.encode(data_spans, parity_spans,
                         [&](int, std::size_t done, std::size_t total) {
                             AXIOM_CHECK(done <= total && done >= last_progress);
                             last_progress = done;
                         });
            AXIOM_CHECK(last_progress == config.length);
            auto crc = axiom::core::crc32_init();
            for (const auto& shard : parity) crc = axiom::core::crc32_update(crc, shard);
            AXIOM_CHECK(axiom::core::crc32_final(crc) == config.parity_crc);

            // Lose as many shards as there is parity (spread across data and parity)
            // and rebuild them.
            std::vector<std::vector<std::uint8_t>> shards = data;
            shards.insert(shards.end(), parity.begin(), parity.end());
            const auto original = shards;
            std::vector<bool> present(shards.size(), true);
            for (int lost = 0; lost < config.parity; ++lost) {
                const auto index = static_cast<std::size_t>(
                    (static_cast<std::size_t>(lost) * 7 + 1) % shards.size());
                present[index] = false;
                std::fill(shards[index].begin(), shards[index].end(), std::uint8_t{0xEE});
            }
            AXIOM_CHECK(codec.reconstruct(shards, present));
            AXIOM_CHECK(shards == original);
        }
    }
    AXIOM_CHECK(kernels_run >= 2);  // at least "scalar" and "auto"
    AXIOM_CHECK(axiom::core::reed_solomon_select_kernel("auto"));
    AXIOM_CHECK(!axiom::core::reed_solomon_select_kernel("no-such-kernel"));
}

#if !defined(_WIN32)
// Secrets are created readable by their owner alone, with no moment at which the
// file exists with wider access; whatever the process umask.
void test_exclusive_file_owner_only() {
    const auto root = make_temp_dir();
    const auto previous_umask = ::umask(0);  // let only the requested mode show
    using Create = axiom::core::ExclusiveFile::Create;
    std::error_code error;
    {
        axiom::core::ExclusiveFile secret;
        AXIOM_CHECK(secret.create_new(root / "secret", error, true) == Create::created);
        AXIOM_CHECK(secret.write(bytes_from_string("key bytes")));
        AXIOM_CHECK(secret.sync());
        AXIOM_CHECK(secret.close());
        axiom::core::ExclusiveFile ordinary;
        AXIOM_CHECK(ordinary.create_new(root / "ordinary", error) == Create::created);
        AXIOM_CHECK(ordinary.close());
        axiom::core::ExclusiveFile again;
        AXIOM_CHECK(again.create_new(root / "secret", error, true) == Create::exists);
    }
    ::umask(previous_umask);
    struct ::stat status {};
    AXIOM_CHECK(::stat((root / "secret").c_str(), &status) == 0);
    AXIOM_CHECK((status.st_mode & 0777) == 0600);
    AXIOM_CHECK(::stat((root / "ordinary").c_str(), &status) == 0);
    AXIOM_CHECK((status.st_mode & 0777) == 0666);
    AXIOM_CHECK(read_all(root / "secret") == bytes_from_string("key bytes"));

    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

double process_cpu_seconds() {
#if defined(_WIN32)
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const auto ticks = [](const FILETIME& time) {
        return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 1e7;
#else
    struct ::rusage usage {};
    ::getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
           static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

// Helper threads sleep until there is something to do. They used to wake every
// 100 microseconds to look, which kept an idle pool busy; and a task submitted to
// a sleeping pool must still be picked up, with or without anyone waiting on it.
void test_task_executor_sleeps_and_wakes() {
    {
        axiom::core::TaskExecutor executor(8);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let the pool settle
        const auto before = process_cpu_seconds();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const auto burned = process_cpu_seconds() - before;
        AXIOM_CHECK(burned < 0.1);  // an idle pool of seven helpers used to burn about 0.3 s
    }

    axiom::core::TaskExecutor executor(6);
    // Fire and forget, with gaps long enough for every helper to fall asleep:
    // nobody waits on these futures, so only the submit's wake-up can start them.
    constexpr std::size_t kTasks = 300;
    std::atomic_size_t done = 0;
    std::vector<std::future<void>> futures;
    for (std::size_t i = 0; i < kTasks; ++i) {
        futures.push_back(executor.submit([&done] { done.fetch_add(1, std::memory_order_relaxed); }));
        std::this_thread::sleep_for(std::chrono::microseconds(700));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (done.load(std::memory_order_relaxed) != kTasks &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    AXIOM_CHECK(done.load() == kTasks);
    for (auto& future : futures) executor.wait(future);

    // Waiting on a task that a sleeping helper has to run, repeatedly.
    for (int round = 0; round < 200; ++round) {
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        auto future = executor.submit([round] { return round * 2; });
        AXIOM_CHECK(executor.wait(future) == round * 2);
    }

    // Parents that fan out and wait while others do the same, from several
    // external threads at once.
    std::atomic_size_t total = 0;
    std::vector<std::thread> producers;
    for (int producer = 0; producer < 4; ++producer) {
        producers.emplace_back([&] {
            for (int i = 0; i < 100; ++i) {
                auto parent = executor.submit([&] {
                    std::vector<std::future<std::size_t>> children;
                    for (std::size_t child = 0; child < 8; ++child) {
                        children.push_back(executor.submit([child] { return child; }));
                    }
                    std::size_t sum = 0;
                    for (auto& child : children) sum += executor.wait(child);
                    return sum;
                });
                total.fetch_add(executor.wait(parent), std::memory_order_relaxed);
            }
        });
    }
    for (auto& producer : producers) producer.join();
    AXIOM_CHECK(total.load() == 4u * 100u * 28u);
}

// External-codec payloads are made of independent chunks, which are encoded and
// decoded on several threads. The result must not depend on how many, and a bad
// chunk must fail the whole payload rather than hang or be skipped.
void test_external_codec_parallel_chunks() {
    std::vector<std::uint8_t> input(5u << 20);
    std::mt19937 random(0xC40C4u);
    for (std::size_t index = 0; index < input.size(); ++index) {
        // Runs and structure, so chunks differ yet compress.
        input[index] = static_cast<std::uint8_t>(
            (index / 977) % 61 + ((random() & 15u) == 0 ? random() & 0xFFu : 0u));
    }
    for (const auto method : {axiom::CompressionMethod::zstandard, axiom::CompressionMethod::lzma2,
                              axiom::CompressionMethod::deflate}) {
        axiom::CompressionOptions options;
        options.method = method;
        options.block_size = 512u << 10;
        options.enable_file_filters = false;
        axiom::apply_compression_level(options, 5);

        options.thread_count = 1;
        const auto serial = axiom::compress(input, options);
        for (const std::size_t threads : {std::size_t{2}, std::size_t{4}, std::size_t{0}}) {
            options.thread_count = threads;
            AXIOM_CHECK(axiom::compress(input, options) == serial);
        }
        AXIOM_CHECK(serial.size() < input.size());

        for (const std::size_t threads : {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{0}}) {
            axiom::DecompressionOptions decode;
            decode.thread_count = threads;
            std::uint64_t last_progress = 0;
            decode.decoded_bytes_progress = [&](std::uint64_t done, std::uint64_t total) {
                AXIOM_CHECK(done <= total && done >= last_progress);
                last_progress = done;
            };
            AXIOM_CHECK(axiom::decompress(serial, decode) == input);
            AXIOM_CHECK(last_progress == input.size());
        }

        // Damage inside different chunks of the payload: every one is refused.
        for (const double position : {0.2, 0.5, 0.8}) {
            auto damaged = serial;
            const auto at = static_cast<std::size_t>(static_cast<double>(damaged.size()) * position);
            damaged[at] ^= 0xFFu;
            damaged[at + 1] ^= 0xA5u;
            axiom::DecompressionOptions decode;
            decode.thread_count = 4;
            expect_throws([&] { (void)axiom::decompress(damaged, decode); });
        }

        // Cancelled work is abandoned cleanly, with every task finished first.
        auto cancelled = std::make_shared<axiom::OperationControl>();
        cancelled->request_cancel();
        options.thread_count = 4;
        options.operation = cancelled;
        expect_throws([&] { (void)axiom::compress(input, options); });
    }
}

// The optimal parser answers "how far does this repeat distance match here?" for
// every position, and derives the answer from the previous position's when it can.
// That is only a shortcut if the parse is unchanged: the expected checksums were
// computed with the parser that rescanned every time, on input made of long runs,
// short periods, noisy periods and blocks repeated at varying distances.
void test_optimal_parser_matches_reference() {
    std::mt19937 rng(0x5EED5u);
    std::vector<std::uint8_t> input;
    const auto append_run = [&](std::uint8_t value, std::size_t count) {
        input.insert(input.end(), count, value);
    };
    const auto append_period = [&](std::size_t period, std::size_t count, unsigned noise) {
        std::vector<std::uint8_t> unit(period);
        for (auto& byte : unit) byte = static_cast<std::uint8_t>(rng());
        for (std::size_t i = 0; i < count; ++i) {
            std::uint8_t byte = unit[i % period];
            if (noise != 0 && (rng() % noise) == 0) {
                byte ^= static_cast<std::uint8_t>(1 + rng() % 255);
            }
            input.push_back(byte);
        }
    };
    append_run(0, 70000);
    append_period(2, 40000, 0);
    append_period(7, 60000, 400);
    append_run(0xAB, 3000);
    append_period(33, 50000, 90);
    for (int block = 0; block < 40; ++block) {
        std::vector<std::uint8_t> chunk(static_cast<std::size_t>(120 + block));
        for (auto& byte : chunk) byte = static_cast<std::uint8_t>(rng() & 0x3F);
        for (int copy = 0; copy < 6; ++copy) {
            input.insert(input.end(), chunk.begin(), chunk.end());
            const std::size_t gap = rng() % 300;
            for (std::size_t i = 0; i < gap; ++i) input.push_back(static_cast<std::uint8_t>(rng()));
        }
    }
    append_run(0, 20000);
    const std::string text =
        "the quick brown fox jumps over the lazy dog while the five boxing wizards jump quickly. ";
    for (int i = 0; i < 2000; ++i) input.insert(input.end(), text.begin(), text.end());
    AXIOM_CHECK(input.size() == 488761);

    struct Expected {
        int level;
        std::size_t size;
        std::uint32_t crc;
    };
    for (const Expected expected : {Expected{7, 51614, 0x49039978u}, Expected{9, 48076, 0x83d8e9d5u}}) {
        axiom::CompressionOptions options;
        axiom::apply_compression_level(options, expected.level);
        options.window_size = input.size();
        const auto greedy = axiom::codec::encode_lz77(input, options);
        const auto optimal = axiom::codec::encode_lz77_optimal(input, options, &greedy);
        AXIOM_CHECK(optimal.size() == expected.size);
        auto crc = axiom::core::crc32_init();
        crc = axiom::core::crc32_update(crc, optimal);
        AXIOM_CHECK(axiom::core::crc32_final(crc) == expected.crc);
        AXIOM_CHECK(axiom::codec::decode_lz77(optimal, input.size()) == input);
    }
}

// ExclusiveFile creates a file only where nothing exists and never through a link.
void test_exclusive_file_refuses_existing_names() {
    const auto root = make_temp_dir();
    const auto outside = root / "outside";
    write_all(outside, bytes_from_string("untouched"));
    write_all(root / "regular", bytes_from_string("untouched"));
    fs::create_directories(root / "directory");

    using Create = axiom::core::ExclusiveFile::Create;
    std::error_code error;
    {
        axiom::core::ExclusiveFile file;
        AXIOM_CHECK(file.create_new(root / "regular", error) == Create::exists);
        AXIOM_CHECK(!file.is_open());
        AXIOM_CHECK(file.create_new(root / "directory", error) == Create::exists);
        AXIOM_CHECK(!file.is_open());
    }
#if !defined(_WIN32)
    std::error_code link_error;
    fs::create_symlink(outside, root / "to-existing", link_error);
    fs::create_symlink(root / "missing", root / "dangling", link_error);
    if (!link_error) {
        axiom::core::ExclusiveFile file;
        AXIOM_CHECK(file.create_new(root / "to-existing", error) == Create::exists);
        AXIOM_CHECK(file.create_new(root / "dangling", error) == Create::exists);
        AXIOM_CHECK(!fs::exists(root / "missing"));
    }
#endif
    AXIOM_CHECK(read_all(outside) == bytes_from_string("untouched"));
    AXIOM_CHECK(read_all(root / "regular") == bytes_from_string("untouched"));

    // A fresh name is created, written, and closed cleanly.
    axiom::core::ExclusiveFile created;
    AXIOM_CHECK(created.create_new(root / "fresh", error) == Create::created);
    const auto payload = bytes_from_string("hello");
    AXIOM_CHECK(created.write(payload));
    AXIOM_CHECK(created.close());
    AXIOM_CHECK(read_all(root / "fresh") == payload);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Staging names are unique, recognisable, and fit whatever the target's name fits.
void test_staging_names() {
    const auto root = make_temp_dir();
    std::set<std::string> seen;
    for (int i = 0; i < 16; ++i) {
        axiom::core::StagedFile staged(root / "name.txt");
        const auto name = staged.path().filename().string();
        AXIOM_CHECK(name.starts_with("name.txt."));
        AXIOM_CHECK(name.ends_with(".axtmp"));
        AXIOM_CHECK(seen.insert(name).second);
        AXIOM_CHECK(fs::exists(staged.path()));
    }
    AXIOM_CHECK(fs::is_empty(root));  // every staged file removed itself

    // A name that is legal on its own must still be stageable.
    const std::string long_name(240, 'n');
    {
        axiom::core::StagedFile staged(root / long_name);
        AXIOM_CHECK(staged.path().filename().string().size() <= 255);
        AXIOM_CHECK(staged.path().filename().string().ends_with(".axtmp"));
        AXIOM_CHECK(staged.write(bytes_from_string("x")));
        staged.dismiss();
        AXIOM_CHECK(staged.close());
        const auto kept = staged.path();
        AXIOM_CHECK(fs::exists(kept));
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A tiny archive that declares an enormous original size must be rejected before
// the decoder tries to expand it (decompression bomb).
void test_decompress_bomb() {
    auto archive = axiom::compress(bytes_from_string(std::string(64, 'a')));
    AXIOM_CHECK(archive.size() > 20);
    // original_size is the u64 at offset 12 (after magic[8], version u16, codec, flags).
    for (int i = 0; i < 8; ++i) {
        archive[12 + i] = 0xFFu;  // ~2^64 declared output
    }
    expect_throws([&] { (void)axiom::decompress(archive); });
    // Decoding never started, so peak memory stayed tiny.
}

void test_split_stream_size_bomb() {
    const std::vector<std::uint8_t> archive{
        0x41, 0x58, 0x49, 0x4f, 0x4d, 0x43, 0x31, 0x00, 0x04, 0x00, 0x05, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xa2, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0x03, 0x02, 0x0a, 0xdc,
        0xff, 0xb1, 0xc7, 0x61, 0x78, 0x69, 0x6f, 0x6d, 0x31, 0x31, 0x46, 0x6f,
        0x72, 0xa2, 0x04, 0x00, 0x01, 0x00, 0x00,
    };

    axiom::DecompressionOptions options;
    options.max_output_size = std::size_t{16} << 20;
    expect_throws([&] { (void)axiom::decompress(archive, options); });
}

// ---- mutation fuzzing ------------------------------------------------------

void mutate(std::vector<std::uint8_t>& bytes, std::mt19937& rng) {
    if (bytes.empty()) {
        bytes.push_back(static_cast<std::uint8_t>(rng()));
        return;
    }
    const int operations = 1 + static_cast<int>(rng() % 4);
    for (int i = 0; i < operations; ++i) {
        switch (rng() % 4) {
            case 0:
                bytes[rng() % bytes.size()] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
                break;
            case 1:
                bytes[rng() % bytes.size()] = static_cast<std::uint8_t>(rng());
                break;
            case 2:
                if (bytes.size() > 1) {
                    bytes.resize(1 + rng() % bytes.size());
                }
                break;
            default:
                bytes.insert(bytes.begin() + (rng() % (bytes.size() + 1)),
                             static_cast<std::uint8_t>(rng()));
                break;
        }
    }
}

// Feed mutated single-stream archives to the decoder. The contract: it returns a
// value or throws std::exception. It must never crash, read out of bounds, or
// hang. (Run under a Debug build or a sanitizer to catch OOB that would not
// otherwise fault.)
void fuzz_decompress(unsigned iterations) {
    std::vector<std::vector<std::uint8_t>> seeds;
    seeds.push_back(axiom::compress(bytes_from_string(std::string(3000, 'a'))));
    {
        std::string s;
        for (int i = 0; i < 400; ++i) {
            s += "the quick brown fox jumps over ";
        }
        seeds.push_back(axiom::compress(bytes_from_string(s)));
    }
    {
        std::vector<std::uint8_t> v(4000);
        std::mt19937 r(7);
        std::generate(v.begin(), v.end(), [&] { return static_cast<std::uint8_t>(r()); });
        seeds.push_back(axiom::compress(v));
    }
    {
        axiom::CompressionOptions options;
        options.enable_optimal_parser = true;
        seeds.push_back(axiom::compress(bytes_from_string(std::string(2000, 'x') + "tail"), options));
    }
    // A small output cap keeps the fuzz itself bounded and exercises the
    // decompression-bomb guard on every iteration.
    constexpr std::size_t kFuzzOutputCap = std::size_t{8} << 20;  // 8 MiB
    axiom::DecompressionOptions options;
    options.max_output_size = kFuzzOutputCap;
    for (const auto& seed : seeds) {
        AXIOM_CHECK(!seed.empty());
        (void)axiom::decompress(seed, options);  // valid seeds must decode
    }

    std::mt19937 rng(0xF02Du);
    for (unsigned i = 0; i < iterations; ++i) {
        auto candidate = seeds[rng() % seeds.size()];
        mutate(candidate, rng);
        try {
            (void)axiom::decompress(candidate, options);
        } catch (const std::exception&) {
            // expected: malformed input is rejected, not crashed on
        }
    }
}

// Feed mutated archive containers to the directory parser and block decoder.
void fuzz_archive(unsigned iterations) {
    const auto root = make_temp_dir();
    const auto src = root / "s";
    fs::create_directories(src / "sub");
    write_all(src / "a.txt", bytes_from_string(std::string(800, 'q') + "data"));
    std::vector<std::uint8_t> bin(2500);
    for (std::size_t i = 0; i < bin.size(); ++i) {
        bin[i] = static_cast<std::uint8_t>((i * 11) & 0xFF);
    }
    write_all(src / "sub" / "b.bin", bin);

    const auto archive = root / "seed.axar";
    axiom::create_archive({src}, archive, {});
    const auto seed = read_all(archive);
    AXIOM_CHECK(!seed.empty());

    const auto bad = root / "fuzz.axar";
    std::mt19937 rng(0xA17Cu);
    for (unsigned i = 0; i < iterations; ++i) {
        auto candidate = seed;
        mutate(candidate, rng);
        write_all(bad, candidate);
        try {
            (void)axiom::list_archive(bad);
        } catch (const std::exception&) {
        }
        if (i % 3 == 0) {
            try {
                axiom::test_archive(bad);
            } catch (const std::exception&) {
            }
        }
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

}  // namespace

// ---- corpora shared by the codec suites ------------------------------------

std::string make_repeated_corpus() {
    std::string repeated;
    for (int i = 0; i < 2000; ++i) {
        repeated += "function compressBlock(input, context) { return input + context; }\n";
    }
    return repeated;
}

std::vector<std::uint8_t> make_binary_corpus() {
    std::vector<std::uint8_t> binary;
    for (int i = 0; i < 4096; ++i) {
        binary.push_back(static_cast<std::uint8_t>((i * 31) & 0xFF));
    }
    return binary;
}

// Interleave several recurring substrings so the parser sees a handful of
// distinct distances that cycle, exercising rep0..rep3 selection and MTF.
std::string make_rep_heavy_corpus() {
    std::string rep_heavy;
    for (int i = 0; i < 1500; ++i) {
        rep_heavy += "alpha_token_one ";
        rep_heavy += "beta_token_two_is_longer ";
        if (i % 2 == 0) rep_heavy += "gamma_three ";
        if (i % 3 == 0) rep_heavy += "delta_four_variant ";
    }
    return rep_heavy;
}

std::vector<std::uint8_t> make_random_corpus() {
    std::mt19937 rng(0xA710CAFEu);
    std::vector<std::uint8_t> random(8192);
    std::generate(random.begin(), random.end(), [&] {
        return static_cast<std::uint8_t>(rng() & 0xFF);
    });
    return random;
}

void test_codec_text_corpus() {
    const std::string repeated = make_repeated_corpus();
    expect_roundtrip({});
    expect_roundtrip(bytes_from_string(repeated));
    expect_external_codec_roundtrip(bytes_from_string(repeated));
    expect_lzma_multichunk_settings_roundtrip();
    test_four_gib_dictionary_boundaries();
    expect_huffman_roundtrip(bytes_from_string(repeated));
    expect_order1_roundtrip(bytes_from_string(repeated));
    expect_rans_roundtrip(bytes_from_string(repeated));
    expect_rans_order1_roundtrip(bytes_from_string(repeated));
    expect_optimal_lz77_roundtrip(bytes_from_string(repeated));
    expect_lazy_lz77_roundtrip(bytes_from_string(repeated));
    expect_tree_lz77_roundtrip(bytes_from_string(repeated));
    // Windows far smaller than the input force the cyclic buffer to wrap and
    // delete nodes repeatedly, covering the slid-window descent and splice paths.
    expect_tree_lz77_windowed_roundtrip(bytes_from_string(repeated), 256);
    expect_tree_lz77_windowed_roundtrip(bytes_from_string(repeated), 1024);
    expect_tree_lz77_windowed_roundtrip(bytes_from_string(repeated), 4099);  // non-power-of-two
    expect_split_stream_roundtrip(bytes_from_string(repeated));
    expect_sequence_stream_roundtrip(bytes_from_string(repeated));
    expect_parallel_block_roundtrip(bytes_from_string(repeated));
    expect_nested_task_executor();
    expect_fast_lz_roundtrip(bytes_from_string(repeated));
}

void test_codec_binary_corpus() {
    const std::vector<std::uint8_t> binary = make_binary_corpus();
    expect_roundtrip(binary);
    expect_huffman_roundtrip(binary);
    expect_order1_roundtrip(binary);
    expect_rans_roundtrip(binary);
    expect_rans_order1_roundtrip(binary);
    expect_optimal_lz77_roundtrip(binary);
    expect_tree_lz77_roundtrip(binary);
    expect_split_stream_roundtrip(binary);
    expect_slot_split_stream_roundtrip(binary);
    test_full_previous_literal_mode();
    expect_sequence_stream_roundtrip(binary);
    expect_fast_lz_roundtrip(binary);
}

void test_codec_repetitive_corpus() {
    const std::string rep_heavy = make_rep_heavy_corpus();
    expect_roundtrip(bytes_from_string(rep_heavy));
    expect_split_stream_roundtrip(bytes_from_string(rep_heavy));
    expect_slot_split_stream_roundtrip(bytes_from_string(rep_heavy));
    expect_sequence_stream_roundtrip(bytes_from_string(rep_heavy));
    expect_fast_lz_roundtrip(bytes_from_string(rep_heavy));
    expect_optimal_lz77_roundtrip(bytes_from_string(rep_heavy));
    expect_tree_lz77_roundtrip(bytes_from_string(rep_heavy));
}

void test_codec_random_corpus() {
    const std::string repeated = make_repeated_corpus();
    const std::vector<std::uint8_t> binary = make_binary_corpus();
    const std::string rep_heavy = make_rep_heavy_corpus();
    const std::vector<std::uint8_t> random = make_random_corpus();
    expect_roundtrip(random);
    expect_order1_roundtrip(random);
    // A grossly truncated adaptive order-1 stream must be rejected: the bit
    // reader allows only the bounded final-flush overrun before throwing
    // instead of synthesizing zero bits until the declared size is reached.
    {
        const auto encoded = axiom::entropy::encode_order1(random);
        AXIOM_CHECK(encoded.has_value());
        const std::vector<std::uint8_t> truncated(
            encoded->begin(), encoded->begin() + static_cast<std::ptrdiff_t>(encoded->size() / 2));
        expect_throws([&] { (void)axiom::entropy::decode_order1(truncated, random.size()); });
    }
    expect_rans_roundtrip(random);
    expect_rans_order1_roundtrip(random);
    // Below the coder's minimum useful size it declines rather than encodes.
    AXIOM_CHECK(!axiom::entropy::encode_rans_order1(
        std::vector<std::uint8_t>(100, 0x41)).has_value());
    expect_tree_lz77_roundtrip(random);
    expect_tree_lz77_windowed_roundtrip(random, 512);
    expect_tree_lz77_windowed_roundtrip(bytes_from_string(rep_heavy), 300);
    expect_tree_lz77_windowed_roundtrip(binary, 128);
    expect_lazy_lz77_roundtrip(random);
    expect_lazy_lz77_roundtrip(binary);
    expect_lazy_lz77_roundtrip(bytes_from_string(rep_heavy));
    expect_fast_entropy_roundtrip(bytes_from_string(repeated));
    expect_fast_entropy_roundtrip(binary);
    expect_fast_entropy_roundtrip(random);
    expect_fast_entropy_roundtrip(bytes_from_string(rep_heavy));
    expect_fast_archive_roundtrip(bytes_from_string(repeated));
    expect_fast_archive_roundtrip(binary);
    expect_fast_archive_roundtrip(random);

    std::vector<std::uint8_t> long_distance;
    long_distance.reserve((96u << 10) * 2);
    for (std::size_t i = 0; i < (96u << 10); ++i) {
        long_distance.push_back(static_cast<std::uint8_t>('A' + (i % 23)));
    }
    long_distance.insert(long_distance.end(), long_distance.begin(), long_distance.end());
    expect_fast_lz_roundtrip(long_distance);
}

void test_stream_checksum_validation() {
    auto archive = axiom::compress(bytes_from_string("checksum validation"));
    archive.back() ^= 0x55u;

    bool failed = false;
    try {
        (void)axiom::decompress(archive);
    } catch (const axiom::FormatError&) {
        failed = true;
    }
    AXIOM_CHECK(failed);
}

// The address bar: what people type and paste, and the labels the drop-down shows.
void test_address_text() {
    using axiom::gui::AddressTarget;
    using axiom::gui::parse_address_text;
    using Kind = AddressTarget::Kind;
    const auto base = fs::temp_directory_path() / "axiom-address" / "here";
    const auto path_of = [&](std::wstring_view text) {
        const auto target = parse_address_text(text, base);
        AXIOM_CHECK(target.has_value() && target->kind == Kind::path);
        return target ? target->path : fs::path{};
    };

    AXIOM_CHECK(!parse_address_text(L"", base));
    AXIOM_CHECK(!parse_address_text(L"   \"  \" ", base));
    AXIOM_CHECK(parse_address_text(L"  this pc ", base)->kind == Kind::computer);
    // Relative to the folder shown, with "." and ".." resolved.
    AXIOM_CHECK(path_of(L"child") == (base / "child").lexically_normal());
    AXIOM_CHECK(path_of(L"..") == base.parent_path());
    AXIOM_CHECK(path_of(L"./a/../b") == (base / "b").lexically_normal());
    // Nothing to be relative to.
    AXIOM_CHECK(!parse_address_text(L"child", fs::path{}));
    // Quotes from "Copy as path", and a trailing separator.
    const fs::path absolute = (base / "sub").lexically_normal();
    AXIOM_CHECK(path_of(L"\"" + absolute.wstring() + L"\"") == absolute);
    AXIOM_CHECK(path_of(absolute.wstring() + std::wstring(1, fs::path::preferred_separator)) ==
                absolute);

    // Inside an archive.
    const fs::path archive = (base / "pack.zip").lexically_normal();
    auto inside = parse_address_text(archive.wstring() + L" :: /docs/./old/../new/", base);
    AXIOM_CHECK(inside && inside->kind == Kind::archive && inside->path == archive &&
                inside->archive_directory == L"docs/new");
    inside = parse_address_text(L"pack.zip :: \\docs\\", base);
    AXIOM_CHECK(inside && inside->path == archive && inside->archive_directory == L"docs");
    inside = parse_address_text(archive.wstring() + L" :: /", base);
    AXIOM_CHECK(inside && inside->archive_directory.empty());
    AXIOM_CHECK(!parse_address_text(L" :: /docs", base));

#if defined(_WIN32)
    AXIOM_CHECK(path_of(L"DATA-A (D:)") == fs::path(L"D:\\"));
    AXIOM_CHECK(path_of(L"Local Disk (c:)") == fs::path(L"C:\\"));
    AXIOM_CHECK(path_of(L"D:") == fs::path(L"D:\\"));
    // "C:\" and "D:\Folder\" as a command line delivers them.
    AXIOM_CHECK(path_of(L"C:\"") == fs::path(L"C:\\"));
    AXIOM_CHECK(path_of(L"D:\\Folder\"") == fs::path(L"D:\\Folder"));
    AXIOM_CHECK(path_of(L"\"C:\\Users") == fs::path(L"C:\\Users"));
    AXIOM_CHECK(path_of(L"d:projects") == fs::path(L"d:\\projects"));
    AXIOM_CHECK(path_of(L"C:/Users/./Public/") == fs::path(L"C:\\Users\\Public"));
    AXIOM_CHECK(path_of(L"C:\\") == fs::path(L"C:\\"));
    AXIOM_CHECK(path_of(L"\\\\server\\share\\folder\\") == fs::path(L"\\\\server\\share\\folder"));
    AXIOM_CHECK(path_of(L"file:///C:/My%20Files/%C3%A4rger") == fs::path(L"C:\\My Files\\\u00e4rger"));
    AXIOM_CHECK(path_of(L"FILE://localhost/C:/x") == fs::path(L"C:\\x"));
    AXIOM_CHECK(path_of(L"file://server/share/x") == fs::path(L"\\\\server\\share\\x"));
    // A folder name may hold brackets; only "(X:)" alone names a drive.
    AXIOM_CHECK(path_of(L"C:\\Backups (D:)") == fs::path(L"C:\\Backups (D:)"));
#else
    AXIOM_CHECK(path_of(L"file:///tmp/My%20Files") == fs::path("/tmp/My Files"));
    AXIOM_CHECK(!parse_address_text(L"file://server/share", base));
#endif
}

void test_file_manager_model() {
    axiom::gui::BrowserItem item;
    item.kind = axiom::gui::BrowserItemKind::file;
    item.name = L"Quarterly Report.cpp";
    item.type = L"C++ Source File";
    item.filesystem_path = L"C:\\Work\\Quarterly Report.cpp";
    item.size = 12ull << 20;
    item.modified = L"2026-08-29 14:15";

    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"quarterly"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"\"quarterly report\""));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"*.cpp"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"name:report"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"type:file"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"ext:cpp"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"path:work"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"C:\\Work"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"size:>=10MB"));
    AXIOM_CHECK(!axiom::gui::browser_item_matches_filter(item, L"size:<10MB"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(item, L"date:>=2026-01-01"));
    AXIOM_CHECK(!axiom::gui::browser_item_matches_filter(item, L"date:>2026-08-29"));
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(
        item, L"*.cpp size:>1MB -name:draft"));
    AXIOM_CHECK(!axiom::gui::browser_item_matches_filter(item, L"-*.cpp"));
    AXIOM_CHECK(!axiom::gui::browser_item_matches_filter(item, L"size:not-a-size"));
    AXIOM_CHECK(!axiom::gui::browser_item_matches_filter(
        item, L"size:>=18446744073709551616B"));

    axiom::gui::BrowserItem unicode_archive_item;
    unicode_archive_item.kind = axiom::gui::BrowserItemKind::file;
    unicode_archive_item.name = L"report.txt";
    unicode_archive_item.archive_path =
        "\xE8\xB5\x84\xE6\x96\x99/report.txt";  // U+8D44 U+6599
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(
        unicode_archive_item, L"path:\u8d44\u6599"));

    axiom::gui::BrowserItem parent;
    parent.kind = axiom::gui::BrowserItemKind::parent;
    AXIOM_CHECK(axiom::gui::browser_item_matches_filter(parent, L"no-match"));

    AXIOM_CHECK(axiom::gui::file_manager_leaf_name_error(L"Results 2026").empty());
    AXIOM_CHECK(!axiom::gui::file_manager_leaf_name_error(L"").empty());
    AXIOM_CHECK(!axiom::gui::file_manager_leaf_name_error(L"CON.txt").empty());
    AXIOM_CHECK(!axiom::gui::file_manager_leaf_name_error(L"bad/name").empty());
    AXIOM_CHECK(!axiom::gui::file_manager_leaf_name_error(L"trailing.").empty());

    AXIOM_CHECK(axiom::gui::extraction_folder_name(L"backup.tar.gz") == L"backup");
    AXIOM_CHECK(axiom::gui::extraction_folder_name(L"photos.part003.axar") == L"photos");
    AXIOM_CHECK(axiom::gui::extraction_folder_name(L"set.part01.rar") == L"set");
    AXIOM_CHECK(axiom::gui::extraction_folder_name(L"backup.7z.001") == L"backup");
    const auto destinations = axiom::gui::batch_extraction_destinations(
        L"/Output", {L"/A/Report.zip", L"/B/report.7z",
                      L"/B/Data.tar.xz"});
    AXIOM_CHECK(destinations.size() == 3);
    AXIOM_CHECK(destinations[0].filename() == L"Report");
    AXIOM_CHECK(destinations[1].filename() == L"report (2)");
    AXIOM_CHECK(destinations[2].filename() == L"Data");
}

void test_input_filter_patterns() {
    using axiom::core::InputFilter;
    AXIOM_CHECK(InputFilter::wildcard(std::string("*.tmp"), std::string("a.tmp")));
    AXIOM_CHECK(InputFilter::wildcard(std::string("a?c"), std::string("abc")));
    AXIOM_CHECK(!InputFilter::wildcard(std::string("a?c"), std::string("ac")));
    AXIOM_CHECK(InputFilter::wildcard(std::string("src/*"), std::string("src/x/y.cpp")));
    AXIOM_CHECK(InputFilter::wildcard(std::string("**"), std::string("")));
    AXIOM_CHECK(!InputFilter::wildcard(std::string("*.tmp"), std::string("a.tmpx")));

    const InputFilter none;
    AXIOM_CHECK(!none.active());
    AXIOM_CHECK(!none.excluded("a/b.tmp", false));
    AXIOM_CHECK(none.included("a/b.tmp"));

    const InputFilter filter({}, {"*.tmp", "src/build", "cache/", " ./logs/old.log ", ""});
    AXIOM_CHECK(filter.active());
    AXIOM_CHECK(!filter.has_includes());
    AXIOM_CHECK(filter.excluded("x.tmp", false));
    AXIOM_CHECK(filter.excluded("proj/deep/x.tmp", false));
    AXIOM_CHECK(!filter.excluded("proj/x.tmpl", false));
    AXIOM_CHECK(filter.excluded("proj/src/build", true));
    AXIOM_CHECK(filter.excluded("src/build", true));
    AXIOM_CHECK(!filter.excluded("proj/mysrc/build", true));  // only from a folder boundary
    AXIOM_CHECK(filter.excluded("proj/cache", true));
    AXIOM_CHECK(!filter.excluded("proj/cache", false));  // "cache/" is folders only
    AXIOM_CHECK(filter.excluded("app/logs/old.log", false));
#if defined(_WIN32)
    AXIOM_CHECK(filter.excluded("proj/X.TMP", false));
    AXIOM_CHECK(filter.excluded("proj\\Src\\Build", true));
#else
    AXIOM_CHECK(!filter.excluded("proj/X.TMP", false));
#endif

    const InputFilter only({"*.cpp", "docs/*.md"}, {});
    AXIOM_CHECK(only.has_includes());
    AXIOM_CHECK(!only.excluded("a/b.txt", false));
    AXIOM_CHECK(only.included("a/b.cpp"));
    AXIOM_CHECK(only.included("proj/docs/read.md"));
    AXIOM_CHECK(!only.included("proj/read.md"));
    AXIOM_CHECK(!only.included("a/b.txt"));
}

void test_archive_exclude_include() {
    const auto root = make_temp_dir();
    const auto proj = root / "proj";
    fs::create_directories(proj / "src" / "build");
    fs::create_directories(proj / "node_modules" / "pkg");
    fs::create_directories(proj / "docs");
    write_all(proj / "src" / "a.cpp", bytes_from_string("int a;"));
    write_all(proj / "src" / "build" / "a.obj", bytes_from_string("obj"));
    write_all(proj / "node_modules" / "pkg" / "i.js", bytes_from_string("js"));
    write_all(proj / "docs" / "d.md", bytes_from_string("# d"));
    write_all(proj / "scratch.tmp", bytes_from_string("tmp"));

    const auto paths_of = [](const fs::path& archive) {
        std::set<std::string> paths;
        for (const auto& entry : axiom::list_archive(archive)) paths.insert(entry.path);
        return paths;
    };

    for (const char* name : {"excluded.axar", "excluded.zip"}) {
        axiom::CompressionOptions options;
        options.exclude_patterns = {"*.tmp", "node_modules", "src/build"};
        const auto archive = root / name;
        axiom::create_archive({proj}, archive, options);
        const std::set<std::string> expected = {"proj", "proj/src", "proj/src/a.cpp", "proj/docs",
                                                "proj/docs/d.md"};
        AXIOM_CHECK(paths_of(archive) == expected);
    }

    {
        axiom::CompressionOptions options;
        options.include_patterns = {"*.md"};
        const auto archive = root / "included.axar";
        axiom::create_archive({proj}, archive, options);
        const std::set<std::string> expected = {"proj", "proj/docs", "proj/docs/d.md"};
        AXIOM_CHECK(paths_of(archive) == expected);
    }

    {
        // An input that is itself excluded adds nothing.
        axiom::CompressionOptions options;
        options.exclude_patterns = {"*.tmp"};
        const auto archive = root / "top.axar";
        axiom::create_archive({proj / "docs", proj / "scratch.tmp"}, archive, options);
        const std::set<std::string> expected = {"docs", "docs/d.md"};
        AXIOM_CHECK(paths_of(archive) == expected);
    }

    {
        // A sync with excludes drops entries archived before they were excluded.
        const auto archive = root / "synced.axar";
        axiom::create_archive({proj}, archive);
        AXIOM_CHECK(paths_of(archive).count("proj/scratch.tmp") == 1);
        axiom::CompressionOptions options;
        options.exclude_patterns = {"*.tmp", "build/"};
        axiom::sync_archive(std::vector<fs::path>{proj}, archive, options);
        const auto paths = paths_of(archive);
        AXIOM_CHECK(paths.count("proj/scratch.tmp") == 0);
        AXIOM_CHECK(paths.count("proj/src/build") == 0);
        AXIOM_CHECK(paths.count("proj/src/build/a.obj") == 0);
        AXIOM_CHECK(paths.count("proj/node_modules/pkg/i.js") == 1);
        AXIOM_CHECK(paths.count("proj/src/a.cpp") == 1);
    }

    {
        // The GUI's update preview sees the same set.
        axiom::CompressionOptions options;
        options.exclude_patterns = {"*.tmp", "node_modules"};
        const auto plan = axiom::gui::build_archive_update_plan(
            {{proj, "proj"}}, {}, axiom::gui::ArchiveUpdateMode::update_newer,
            axiom::ArchiveFormat::axar, root / "plan.axar", options);
        std::set<std::string> planned;
        for (const auto& item : plan.items) planned.insert(item.archive_path);
        AXIOM_CHECK(planned.count("proj/src/build/a.obj") == 1);
        AXIOM_CHECK(planned.count("proj/scratch.tmp") == 0);
        AXIOM_CHECK(planned.count("proj/node_modules") == 0);
        AXIOM_CHECK(planned.count("proj/node_modules/pkg/i.js") == 0);
    }
    fs::remove_all(root);
}

void test_extract_batch_rules() {
    using axiom::gui::archive_folder_name;
    AXIOM_CHECK(archive_folder_name("D:/x/photos.zip") == L"photos");
    AXIOM_CHECK(archive_folder_name("src.tar.gz") == L"src");
    AXIOM_CHECK(archive_folder_name("src.TAR.XZ") == L"src");
    AXIOM_CHECK(archive_folder_name("set.part01.rar") == L"set");
    AXIOM_CHECK(archive_folder_name("disk.7z.001") == L"disk");
    AXIOM_CHECK(archive_folder_name("v1.2 release.axar") == L"v1.2 release");
    AXIOM_CHECK(archive_folder_name(".hidden") == L".hidden");
    AXIOM_CHECK(archive_folder_name("noext") == L"noext");

    const std::vector<fs::path> selected = {"a.part1.rar", "a.part2.rar", "b.part2.rar",
                                            "c.7z.001", "c.7z.002", "d.rar", "d.r00",
                                            "e.zip", "e.z01", "f.r00"};
    const std::vector<fs::path> expected = {"a.part1.rar", "b.part2.rar", "c.7z.001",
                                            "d.rar", "e.zip", "f.r00"};
    AXIOM_CHECK(axiom::gui::batch_archives(selected) == expected);

    using axiom::ArchiveEntry;
    using axiom::gui::single_top_folder_named;
    const std::vector<ArchiveEntry> doubled = {{.path = "Photos", .is_directory = true},
                                               {.path = "Photos/a.jpg"},
                                               {.path = "Photos/2024/b.jpg"}};
    AXIOM_CHECK(single_top_folder_named(doubled, L"photos"));
    AXIOM_CHECK(!single_top_folder_named(doubled, L"pics"));
    const std::vector<ArchiveEntry> loose = {{.path = "Photos/a.jpg"}, {.path = "b.jpg"}};
    AXIOM_CHECK(!single_top_folder_named(loose, L"photos"));
    const std::vector<ArchiveEntry> file_named = {{.path = "photos"}};
    AXIOM_CHECK(!single_top_folder_named(file_named, L"photos"));
    AXIOM_CHECK(!single_top_folder_named({}, L"photos"));

    const auto root = make_temp_dir();
    using axiom::gui::ExtractBatchMode;
    using axiom::gui::extract_batch_target;
    const auto archive = root / "photos.zip";
    auto target = extract_batch_target(archive, doubled, ExtractBatchMode::own_folder);
    AXIOM_CHECK(target.destination == root && target.shown == root / "photos");
    target = extract_batch_target(archive, loose, ExtractBatchMode::own_folder);
    AXIOM_CHECK(target.destination == root / "photos");
    fs::create_directories(root / "photos");
    target = extract_batch_target(archive, loose, ExtractBatchMode::own_folder);
    AXIOM_CHECK(target.destination == root / "photos (2)");
    target = extract_batch_target(archive, doubled, ExtractBatchMode::own_folder);
    AXIOM_CHECK(target.destination == root / "photos (2)");
    target = extract_batch_target(archive, loose, ExtractBatchMode::here);
    AXIOM_CHECK(target.destination == root);
    fs::remove_all(root);
}

void test_separate_archive_paths() {
    const auto root = make_temp_dir();
    fs::create_directories(root / "Photos");
    write_all(root / "report.docx", bytes_from_string("r"));
    write_all(root / "report.txt", bytes_from_string("r"));
    write_all(root / "notes.zip", bytes_from_string("existing"));
    write_all(root / "notes", bytes_from_string("n"));
    const auto paths = axiom::gui::separate_archive_paths(
        {root / "Photos", root / "report.docx", root / "report.txt", root / "notes"}, root, L".zip");
    AXIOM_CHECK(paths.size() == 4);
    AXIOM_CHECK(paths[0] == root / "Photos.zip");
    AXIOM_CHECK(paths[1] == root / "report.zip");
    AXIOM_CHECK(paths[2] == root / "report (2).zip");
    AXIOM_CHECK(paths[3] == root / "notes (2).zip");

    write_all(root / "set.part1.rar", bytes_from_string("1"));
    write_all(root / "set.part2.rar", bytes_from_string("2"));
    write_all(root / "set.part3.rar", bytes_from_string("3"));
    write_all(root / "other.part1.rar", bytes_from_string("o"));
    const auto volumes = axiom::gui::archive_volume_files(root / "set.part1.rar");
    const std::vector<fs::path> expected_volumes = {root / "set.part1.rar", root / "set.part2.rar",
                                                    root / "set.part3.rar"};
    AXIOM_CHECK(volumes == expected_volumes);
    AXIOM_CHECK(axiom::gui::archive_volume_files(root / "notes.zip").size() == 1);
    fs::remove_all(root);
}

void test_archive_update_plan_model() {
    const auto root = make_temp_dir();
    const auto source = root / "source";
    fs::create_directories(source);
    write_all(source / "newer.txt", bytes_from_string("newer source bytes"));
    write_all(source / "same.txt", bytes_from_string("same"));
    write_all(source / "new.txt", bytes_from_string("new entry"));

    const auto source_mtime = [](const fs::path& path) {
        std::error_code error;
        const auto stamp = fs::last_write_time(path, error);
        AXIOM_CHECK(!error);
        return axiom::to_unix_seconds(stamp);
    };
    const auto newer_mtime = source_mtime(source / "newer.txt");
    const auto same_mtime = source_mtime(source / "same.txt");
    std::vector<axiom::ArchiveEntry> existing = {
        {.path = "source", .is_directory = true},
        {.path = "source/newer.txt", .size = 5, .mtime = newer_mtime - 10},
        {.path = "source/same.txt", .size = 4, .mtime = same_mtime},
        {.path = "source/archive-only.txt", .size = 12, .mtime = same_mtime},
    };
    const std::vector<axiom::ArchiveInput> mapped = {{source, "source"}};

    const auto update = axiom::gui::build_archive_update_plan(
        mapped, existing, axiom::gui::ArchiveUpdateMode::update_newer,
        axiom::ArchiveFormat::axar, root / "test.axar");
    AXIOM_CHECK(update.added == 1);
    AXIOM_CHECK(update.replaced == 1);
    AXIOM_CHECK(update.removed == 0);
    AXIOM_CHECK(update.conflicts == 0);
    AXIOM_CHECK(update.has_changes());

    const auto action_for = [](const axiom::gui::ArchiveUpdatePlan& plan,
                               std::string_view path) {
        const auto found = std::find_if(
            plan.items.begin(), plan.items.end(), [path](const auto& item) {
                return item.archive_path == path;
            });
        AXIOM_CHECK(found != plan.items.end());
        return found->action;
    };
    AXIOM_CHECK(action_for(update, "source/newer.txt") ==
                axiom::gui::ArchiveUpdatePlanAction::replace);
    AXIOM_CHECK(action_for(update, "source/same.txt") ==
                axiom::gui::ArchiveUpdatePlanAction::unchanged);
    AXIOM_CHECK(action_for(update, "source/new.txt") ==
                axiom::gui::ArchiveUpdatePlanAction::add);

    const auto freshen = axiom::gui::build_archive_update_plan(
        mapped, existing, axiom::gui::ArchiveUpdateMode::fresh_existing,
        axiom::ArchiveFormat::axar);
    AXIOM_CHECK(freshen.added == 0);
    AXIOM_CHECK(freshen.replaced == 1);
    AXIOM_CHECK(freshen.ignored == 1);
    AXIOM_CHECK(action_for(freshen, "source/new.txt") ==
                axiom::gui::ArchiveUpdatePlanAction::ignored);

    const auto sync = axiom::gui::build_archive_update_plan(
        mapped, existing, axiom::gui::ArchiveUpdateMode::synchronize,
        axiom::ArchiveFormat::axar);
    AXIOM_CHECK(sync.added == 1);
    AXIOM_CHECK(sync.replaced == 1);
    AXIOM_CHECK(sync.removed == 1);
    AXIOM_CHECK(sync.removed_bytes == 12);
    AXIOM_CHECK(action_for(sync, "source/archive-only.txt") ==
                axiom::gui::ArchiveUpdatePlanAction::remove);

    const auto duplicate = axiom::gui::build_archive_update_plan(
        {{source / "same.txt", "duplicate.txt"},
         {source / "new.txt", "duplicate.txt"}},
        {}, axiom::gui::ArchiveUpdateMode::update_newer,
        axiom::ArchiveFormat::axar);
    AXIOM_CHECK(duplicate.conflicts == 2);
    AXIOM_CHECK(!duplicate.can_apply());

    const auto type_conflict = axiom::gui::build_archive_update_plan(
        mapped, {{.path = "source", .size = 1}},
        axiom::gui::ArchiveUpdateMode::synchronize,
        axiom::ArchiveFormat::axar);
    AXIOM_CHECK(type_conflict.conflicts != 0);
    AXIOM_CHECK(!type_conflict.can_apply());

    write_all(source / "new.txt", bytes_from_string("changed after approval"));
    const auto changed = axiom::gui::build_archive_update_plan(
        mapped, existing, axiom::gui::ArchiveUpdateMode::update_newer,
        axiom::ArchiveFormat::axar, root / "test.axar");
    AXIOM_CHECK(!axiom::gui::equivalent_archive_update_plans(update, changed));

    std::error_code error;
    fs::remove_all(root, error);
}

// ---- registry --------------------------------------------------------------

struct RegisteredTest {
    const char* name;
    void (*run)();
};

void run_fuzz_decompress() { fuzz_decompress(20000); }
void run_fuzz_archive() { fuzz_archive(1500); }

// Every test is listed here and every entry is registered with CTest as its own
// case. AXIOM_CHECK aborts the process on failure -- which it must, because
// checks run inside callbacks that the library invokes behind its own
// catch(...) handlers, where a thrown failure would be swallowed. Giving each
// test its own process is what keeps one abort from hiding the rest.
constexpr RegisteredTest kTests[] = {
    {"codec_text_corpus", test_codec_text_corpus},
    {"codec_binary_corpus", test_codec_binary_corpus},
    {"codec_repetitive_corpus", test_codec_repetitive_corpus},
    {"codec_random_corpus", test_codec_random_corpus},
    {"stream_checksum_validation", test_stream_checksum_validation},
    {"file_manager_model", test_file_manager_model},
    {"address_text", test_address_text},
    {"archive_update_plan_model", test_archive_update_plan_model},
    {"input_filter_patterns", test_input_filter_patterns},
    {"archive_exclude_include", test_archive_exclude_include},
    {"extract_batch_rules", test_extract_batch_rules},
    {"separate_archive_paths", test_separate_archive_paths},
    {"compression_level_presets", test_compression_level_presets},
    {"swarm_extended_levels", test_swarm_extended_levels},
    {"reversible_transforms_and_v7", test_reversible_transforms_and_v7},
    {"filtered_axar_roundtrip", test_filtered_axar_roundtrip},
    {"crc32", test_crc32},
    {"benchmark_corpus_generator", test_benchmark_corpus_generator},
    {"benchmark_statistics", test_benchmark_statistics},
    {"blake3", test_blake3},
    {"reed_solomon", test_reed_solomon},
    {"rans_edges", test_rans_edges},
    {"rans_contextual_edges", test_rans_contextual_edges},
    {"archive_roundtrip", test_archive_roundtrip},
    {"axar_version_fixtures_and_validation", test_axar_version_fixtures_and_validation},
    {"format_freeze_golden_profiles", test_format_freeze_golden_profiles},
    {"archive_open_matches_separate_queries", test_archive_open_matches_separate_queries},
    {"external_codec_axar_roundtrip", test_external_codec_axar_roundtrip},
    {"large_lzma2_solid_profile", test_large_lzma2_solid_profile},
    {"axar_seekable_extraction", test_axar_seekable_extraction},
    {"archive_provider_layer", test_archive_provider_layer},
    {"zip_provider_layer", test_zip_provider_layer},
    {"zip_direct_split_creation", test_zip_direct_split_creation},
    {"safe_file_replacement", test_safe_file_replacement},
    {"source_tree_walk", test_source_tree_walk},
    {"file_search_query", test_file_search_query},
    {"file_search_walk", test_file_search_walk},
    {"file_search_sort_exclude", test_file_search_sort_exclude},
    {"file_search_content_pattern", test_file_search_content_pattern},
#if defined(_WIN32)
    {"skip_unreadable_archive_inputs", test_skip_unreadable_archive_inputs},
    {"windows_security_descriptor_restore", test_windows_security_descriptor_restore},
    {"source_probe_matches_path_queries", test_source_probe_matches_path_queries},
    {"unicode_path_archive_probe", test_unicode_path_archive_probe},
    {"unicode_archive_entry_names", test_unicode_archive_entry_names},
    {"iso_native_listing_provider_layer", test_iso_native_listing_provider_layer},
    {"system_archive_provider_layer", test_system_archive_provider_layer},
    {"bundled_7z_provider_layer", test_bundled_7z_provider_layer},
    {"mark_of_the_web", test_mark_of_the_web},
    {"file_search_content_walk", test_file_search_content_walk},
    {"seven_zip_long_paths", test_seven_zip_long_paths},
#endif
    {"zip_aes256_encryption", test_zip_aes256_encryption},
    {"zip_aes_data_descriptor_compatibility", test_zip_aes_data_descriptor_compatibility},
    {"zip_zipcrypto_compatibility", test_zip_zipcrypto_compatibility},
    {"archive_symlinks", test_archive_symlinks},
    {"archive_hardlinks", test_archive_hardlinks},
    {"archive_add", test_archive_add},
    {"archive_content_reuse", test_archive_content_reuse},
    {"gui_live_dedup_option_mapping", test_gui_live_dedup_option_mapping},
    {"archive_live_dedup", test_archive_live_dedup},
    {"archive_chunk_pipeline_and_read_plan", test_archive_chunk_pipeline_and_read_plan},
    {"archive_decoded_block_budget", test_archive_decoded_block_budget},
    {"archive_snapshot_shared_executor", test_archive_snapshot_shared_executor},
    {"archive_large_profile_history_integrity", test_archive_large_profile_history_integrity},
    {"archive_snapshots", test_archive_snapshots},
    {"archive_file_manager_apis", test_archive_file_manager_apis},
    {"archive_delete_repack", test_archive_delete_repack},
    {"archive_update_sync", test_archive_update_sync},
    {"archive_single_pass_sync_transaction", test_archive_single_pass_sync_transaction},
    {"archive_comment_lock", test_archive_comment_lock},
    {"archive_recovery_and_volumes", test_archive_recovery_and_volumes},
    {"archive_authenticity_and_sfx", test_archive_authenticity_and_sfx},
    {"sfx_options_and_config", test_sfx_options_and_config},
    {"sfx_config_packaging", test_sfx_config_packaging},
    {"archive_encryption", test_archive_encryption},
    {"archive_encryption_v2_password_slots", test_archive_encryption_v2_password_slots},
    {"archive_encrypted_directory", test_archive_encrypted_directory},
    {"archive_timestamp_conversion", test_archive_timestamp_conversion},
    {"archive_operation_control", test_archive_operation_control},
    {"compression_estimator", test_compression_estimator},
#if defined(_WIN32)
    {"windows_metadata", test_windows_metadata},
    {"archive_ads", test_archive_ads},
    {"archive_sparse_files", test_archive_sparse_files},
#else
    {"archive_xattrs", test_archive_xattrs},
#endif
    {"archive_safety", test_archive_safety},
    {"extract_link_safety", test_extract_link_safety},
    {"exclusive_file_refuses_existing_names", test_exclusive_file_refuses_existing_names},
    {"staging_names", test_staging_names},
    {"encryption_kdf_limits", test_encryption_kdf_limits},
    {"extract_block_size_limit", test_extract_block_size_limit},
    {"replace_file_and_temp_names", test_replace_file_and_temp_names},
    {"task_executor_sleeps_and_wakes", test_task_executor_sleeps_and_wakes},
    {"external_codec_parallel_chunks", test_external_codec_parallel_chunks},
    {"optimal_parser_matches_reference", test_optimal_parser_matches_reference},
    {"reed_solomon_kernels_match_golden", test_reed_solomon_kernels_match_golden},
    {"recovery_survives_scattered_damage", test_recovery_survives_scattered_damage},
#if !defined(_WIN32)
    {"archive_writers_ignore_planted_temporary", test_archive_writers_ignore_planted_temporary},
    {"exclusive_file_owner_only", test_exclusive_file_owner_only},
#endif
    {"archive_directory_findings", test_archive_directory_findings},
    {"archive_rejects_unsafe_ads_names", test_archive_rejects_unsafe_ads_names},
    {"dedup_directory_rejects_non_directory_parent", test_dedup_directory_rejects_non_directory_parent},
    {"creation_rejects_conflicting_destinations", test_creation_rejects_conflicting_destinations},
    {"extract_hardlink_before_target", test_extract_hardlink_before_target},
    {"extract_hardlink_after_updating_target", test_extract_hardlink_after_updating_target},
#if !defined(_WIN32)
    {"extract_staging_name_plant", test_extract_staging_name_plant},
    {"extract_link_then_child_stays_inside", test_extract_link_then_child_stays_inside},
    {"extract_symlink_with_forged_mode", test_extract_symlink_with_forged_mode},
    {"extract_directory_over_file_keeps_file_mode", test_extract_directory_over_file_keeps_file_mode},
    {"extract_existing_link_target", test_extract_existing_link_target},
    {"zip_extract_ignores_planted_link", test_zip_extract_ignores_planted_link},
    {"extract_hardlink_to_skipped_canonical", test_extract_hardlink_to_skipped_canonical},
    {"extract_withholds_set_id_bits", test_extract_withholds_set_id_bits},
    {"extract_directory_replaced_by_link_keeps_target_times",
     test_extract_directory_replaced_by_link_keeps_target_times},
#if defined(__linux__)
    {"extract_withholds_privileged_xattrs", test_extract_withholds_privileged_xattrs},
#endif
#endif
    {"decompress_bomb", test_decompress_bomb},
    {"split_stream_size_bomb", test_split_stream_size_bomb},
    {"sequence_stream_truncation", test_sequence_stream_truncation},
    {"fuzz_decompress", run_fuzz_decompress},
    {"fuzz_archive", run_fuzz_archive},
};


int run_named_test(std::string_view name) {
    for (const auto& entry : kTests) {
        if (name == entry.name) {
            try {
                entry.run();
            } catch (const std::exception& error) {
                std::cerr << "failed: " << entry.name << ": "
                          << error.what() << '\n';
                return 1;
            }
            std::cout << "ok: " << entry.name << '\n';
            return 0;
        }
    }
    std::cerr << "unknown test: " << name << '\n';
    return 2;
}

int main(int argc, char** argv) {
    const std::vector<std::string_view> args(argv + 1, argv + argc);

    // --list lets the build register one CTest case per test without the list
    // being duplicated in CMake.
    if (args.size() == 1 && args[0] == "--list") {
        for (const auto& entry : kTests) {
            std::cout << entry.name << '\n';
        }
        return 0;
    }
    if (args.size() == 2 && args[0] == "--test") {
        return run_named_test(args[1]);
    }
    if (!args.empty()) {
        std::cerr << "usage: axiom_roundtrip [--list | --test <name>]\n";
        return 2;
    }

    // No arguments: run everything in this process, as before. A failing check
    // still aborts here, so CTest -- which runs each case separately -- is the
    // way to see the complete set of failures.
    for (const auto& entry : kTests) {
        entry.run();
    }
    std::cout << "all tests passed (codec + archive + safety + fuzz)\n";
    return 0;
}
