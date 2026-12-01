#include "common/log.hpp"
#include "common/config.hpp"
#include "common/util.hpp"
#include "hydrus/repository.hpp"
#include "hydrus/update.hpp"
#include "stats.hpp"
#include "store/delta.hpp"

#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <zlib.h>

#include <cassert>
#include <iostream>

int main()
{
    using namespace hyd;

    {
        const auto hash = sha256("abc");
        assert(hex_encode(hash) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        const auto parsed = hash_from_hex(hex_encode(hash));
        assert(parsed && *parsed == hash);
        assert(!hash_from_hex("abc"));
    }

    {
        // The PTR carries a few legacy SHA-1/MD5 hash definitions next to the
        // SHA-256 ones. They must be skipped, not parsed as corruption.
        const std::string sha256_hex(64, 'a');
        const std::string sha1_hex(40, 'b');
        const std::string json = "[36, 1, [[0, [[1, \"" + sha256_hex
            + "\"], [2, \"" + sha1_hex + "\"]]]]]";

        uLongf compressed_size = compressBound(json.size());
        Bytes compressed(compressed_size);
        assert(compress2(compressed.data(), &compressed_size,
                   reinterpret_cast<const Bytef*>(json.data()), json.size(), Z_BEST_SPEED) == Z_OK);
        compressed.resize(compressed_size);

        struct Visitor : UpdateVisitor
        {
            int supported = 0;
            int unsupported = 0;

            void on_hash_definition(std::uint32_t hash_id, const Hash& hash) override
            {
                assert(hash_id == 1);
                assert(hex_encode(hash) == std::string(64, 'a'));
                ++supported;
            }

            void on_unsupported_hash_definition(std::uint32_t hash_id, std::string_view encoded) override
            {
                assert(hash_id == 2);
                assert(encoded == std::string(40, 'b'));
                ++unsupported;
            }
        } visitor;

        UpdateParser parser;
        UpdateKind kind = UpdateKind::unknown;
        std::string parse_error;
        assert(parser.parse(compressed, visitor, kind, parse_error));
        assert(kind == UpdateKind::definitions);
        assert(visitor.supported == 1);
        assert(visitor.unsupported == 1);
    }

    {
        const auto sha1 = hash_bytes_from_hex(std::string(40, 'a'));
        assert(sha1 && sha1->size() == 20);
        const auto md5 = hash_bytes_from_hex(std::string(32, 'b'));
        assert(md5 && md5->size() == 16);
        const auto sha256_value = hash_bytes_from_hex(std::string(64, 'c'));
        assert(sha256_value && sha256_value->size() == 32);
        assert(!hash_bytes_from_hex(std::string(42, 'a')));
        assert(!hash_bytes_from_hex(std::string(40, 'z')));
    }

    {
        // Multiple API keys: comma/whitespace separated in config, one per
        // line in the key file, with blanks and comments ignored.
        const std::string first(64, 'a');
        const std::string second(64, 'b');

        std::vector<std::string> keys;
        std::string key_error;
        assert(parse_key_list(first + "," + second, keys, key_error));
        assert(keys.size() == 2);
        assert(keys[0] == first && keys[1] == second);

        keys.clear();
        assert(parse_key_list(first + "\n \t" + second + "\n", keys, key_error));
        assert(keys.size() == 2);

        assert(!parse_key_list("not-a-key", keys, key_error));

        const auto directory = std::filesystem::temp_directory_path()
            / ("hyd-key-test-" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        std::filesystem::create_directories(directory);
        const auto path = directory / "api_access_key";

        assert(write_file_atomic(path,
            "# primary\n" + first + "\n\n" + second + "\n", key_error));

        keys.clear();
        assert(load_key_file(path, keys, key_error));
        assert(keys.size() == 2);
        assert(keys[0] == first && keys[1] == second);

        keys.clear();
        assert(load_key_file(directory / "missing", keys, key_error));
        assert(keys.empty());

        assert(write_file_atomic(path, "garbage\n", key_error));
        keys.clear();
        assert(!load_key_file(path, keys, key_error));

        std::filesystem::remove_all(directory, ec);
    }

    {
        // Unknown types, versions, actions, and shapes must abort the parse
        // rather than silently dropping rows.
        auto compressed = [](std::string_view text) {
            uLongf compressed_size = compressBound(text.size());
            Bytes output(compressed_size);
            assert(compress2(output.data(), &compressed_size,
                       reinterpret_cast<const Bytef*>(text.data()), text.size(), Z_BEST_SPEED) == Z_OK);
            output.resize(compressed_size);
            return output;
        };

        struct NullVisitor : UpdateVisitor
        {
        };

        auto parse = [&](std::string_view json, UpdateVisitor& visitor) {
            auto bytes = compressed(json);
            UpdateParser parser;
            UpdateKind kind = UpdateKind::unknown;
            std::string parse_error;
            const bool ok = parser.parse(bytes, visitor, kind, parse_error);
            return std::pair<bool, std::string>(ok, parse_error);
        };

        NullVisitor null_visitor;

        auto result = parse(R"([36, 1, [[2, [[1, "aa"]]]]])", null_visitor);
        assert(!result.first && result.second.find("unknown definition type") != std::string::npos);

        result = parse(R"([34, 1, [[9, [[0, []]]]]])", null_visitor);
        assert(!result.first && result.second.find("unknown content type") != std::string::npos);

        result = parse(R"([34, 1, [[0, [[7, []]]]]])", null_visitor);
        assert(!result.first && result.second.find("unknown content update action") != std::string::npos);

        result = parse(R"([36, 2, [[0, []]]])", null_visitor);
        assert(!result.first && result.second.find("unsupported update serialisable version") != std::string::npos);

        const std::string odd_hash = "[36, 1, [[0, [[1, \"" + std::string(48, 'a') + "\"]]]]]";
        result = parse(odd_hash, null_visitor);
        assert(!result.first && result.second.find("unsupported 24-byte hash definition") != std::string::npos);

        struct InvalidVisitor : UpdateVisitor
        {
            int invalid = 0;
            void on_invalid_hash_definition(std::uint32_t, std::string_view) override { ++invalid; }
        } invalid_visitor;

        // One of the four known-invalid PTR rows is skipped; other invalid
        // lengths still fail (tested above).
        const std::string known_invalid = R"([36, 1, [[0, [[1, "0000"]]]]])";
        auto known_bytes = compressed(known_invalid);
        UpdateParser known_parser;
        {
            UpdateKind kind = UpdateKind::unknown;
            std::string parse_error;
            assert(known_parser.parse(known_bytes, invalid_visitor, kind, parse_error));
            assert(kind == UpdateKind::definitions);
            assert(invalid_visitor.invalid == 1);
        }

        result = parse(R"([34, 1, [[0, [[0]]]]])", null_visitor);
        assert(!result.first && result.second.find("malformed action row") != std::string::npos);

        // File adds are known, carry no tag data, and remain a valid no-op.
        struct FileVisitor : UpdateVisitor
        {
            int added = 0;
            void on_file_add(std::uint32_t) override { ++added; }
        } file_visitor;

        result = parse(R"([34, 1, [[3, [[0, [[5]]]]]]])", file_visitor);
        assert(result.first && file_visitor.added == 1);

        // A hash id near the uint32 maximum would force the partition bitmap
        // to allocate hundreds of megabytes. Reject it at parse time.
        const std::string huge_id = "[36, 1, [[0, [[1000000001, \""
            + std::string(64, 'a') + "\"]]]]]";
        result = parse(huge_id, null_visitor);
        assert(!result.first && result.second.find("hash id out of range") != std::string::npos);
    }

    {
        // Repository metadata versions are pinned too: silently missing a
        // metadata_slice would mean never downloading new updates.
        RepositoryMetadata metadata;
        std::string metadata_error;

        assert(parse_repository_metadata_json(
            R"([21, 2, [[[0, "metadata_slice"], [2, [37, 1, [[], 1800000000]]]]]])",
            metadata, metadata_error));

        assert(!parse_repository_metadata_json(
            R"([21, 3, [[[0, "metadata_slice"], [2, [37, 1, [[], 1800000000]]]]]])",
            metadata, metadata_error));
        assert(metadata_error.find("HydrusArgs version") != std::string::npos);

        assert(!parse_repository_metadata_json(
            R"([21, 2, [[[0, "metadata_slice"], [2, [37, 2, [[], 1800000000]]]]]])",
            metadata, metadata_error));
        assert(metadata_error.find("metadata_slice has unsupported version") != std::string::npos);

        // Indices are non-negative and begin/end are a sane time range.
        RepositoryMetadata invalid_metadata;

        assert(!parse_repository_metadata_json(
            R"([21, 2, [[[0, "metadata_slice"], [2, [37, 1, [[[-1, [], 10, 20]], 1800000000]]]]]])",
            invalid_metadata, metadata_error));
        assert(metadata_error.find("negative update index") != std::string::npos);

        assert(!parse_repository_metadata_json(
            R"([21, 2, [[[0, "metadata_slice"], [2, [37, 1, [[[0, [], 30, 20]], 1800000000]]]]]])",
            invalid_metadata, metadata_error));
        assert(metadata_error.find("invalid update time range") != std::string::npos);

        assert(parse_repository_metadata_json(
            R"([21, 2, [[[0, "metadata_slice"], [2, [37, 1, [[[0, [], 10, 20]], 1800000000]]]]]])",
            invalid_metadata, metadata_error));
        assert(invalid_metadata.updates.size() == 1);
    }

    {
        // Syncing must use TLS. Plain HTTP is only accepted on loopback, for
        // a local test repository.
        const auto directory = std::filesystem::temp_directory_path()
            / ("hyd-config-test-" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        std::filesystem::create_directories(directory);
        const auto path = directory / "hydd.conf";

        auto write_config = [&](const std::string& url) {
            std::ofstream file(path, std::ios::trunc);
            file << "data_dir = " << (directory / "data").string() << "\n";
            file << "repository_url = " << url << "\n";
        };

        Config config;
        std::string config_error;

        write_config("http://example.com:45871");
        assert(config.load(path, true, config_error));
        assert(!config.finalize(config_error));
        assert(config_error.find("must use https") != std::string::npos);

        // A DNS name that merely starts with 127. is not loopback.
        write_config("http://127.evil.example:45871");
        assert(config.load(path, true, config_error));
        assert(!config.finalize(config_error));

        write_config("ftp://example.com:45871");
        assert(config.load(path, true, config_error));
        assert(!config.finalize(config_error));

        write_config("http://127.0.0.1:45871");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));

        write_config("https://ptr.hydrus.network:45871");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));

        // The default cap is finite; zero explicitly disables it.
        write_config("https://ptr.hydrus.network:45871\nmax_download_bytes = 0\n");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));
        assert(config.max_download_bytes() == 0);

        write_config("https://ptr.hydrus.network:45871\n");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));
        assert(config.max_download_bytes() == 64ull * 1024 * 1024 * 1024);

        // The trust root defaults to the PTR even when the download source is
        // somewhere else. An explicitly empty value disables split trust.
        write_config("https://mirror.example:45871");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));
        assert(config.trust_root() == "https://ptr.hydrus.network:45871");
        assert(config.trust_root_access_key() == config.repository_access_key());

        write_config("https://mirror.example:45871\ntrust_root =\n");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));
        assert(config.trust_root().empty());

        write_config("https://mirror.example:45871\ntrust_root = http://example.com:45871\n");
        assert(config.load(path, true, config_error));
        assert(!config.finalize(config_error));
        assert(config_error.find("trust_root must use https") != std::string::npos);

        write_config("https://mirror.example:45871\ntrust_root = http://127.0.0.1:45871\n");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));
        assert(config.trust_root() == "http://127.0.0.1:45871");

        write_config("https://mirror.example:45871\ntrust_root = https://ptr.example:45871\n"
                     "trust_root_access_key = abc\n");
        assert(config.load(path, true, config_error));
        assert(config.finalize(config_error));
        assert(config.trust_root_access_key() == "abc");

        std::filesystem::remove_all(directory, ec);
    }

    {
        // Update indices are immutable. A metadata slice that changes one is a
        // fork or a corrupt trust root and must be rejected, not merged.
        RepositoryMetadata stored;
        RepositoryUpdate row;
        row.index = 7;
        row.hash = sha256("one");
        row.begin = 100;
        row.end = 200;
        stored.updates[7].push_back(row);

        std::string merge_error;
        RepositoryMetadata identical = stored;
        assert(stored.merge(identical, merge_error));
        assert(stored.updates[7].size() == 1);

        RepositoryMetadata rehashed = stored;
        rehashed.updates[7][0].hash = sha256("two");
        assert(!stored.merge(rehashed, merge_error));
        assert(merge_error.find("index 7") != std::string::npos);
        assert(merge_error.find("changed") != std::string::npos);

        RepositoryMetadata reranged = stored;
        reranged.updates[7][0].begin = 101;
        assert(!stored.merge(reranged, merge_error));
    }

    {
        // Stats rendering: current daemon shape.
        const auto now = now_unix();
        const nlohmann::json health = {
            { "built", true },
            { "store_open", true },
            { "partial", false },
            { "backend", "custom" },
            { "partitions", 16 },
            { "next_index", 4722 },
            { "last_sync_at", now - 3600 },
            { "next_update_due", now + 7200 },
            { "next_check_at", now + 1800 },
            { "estimated_update_applied_at", now + 7200 },
            { "sync_enabled", true },
            { "sync_interval_seconds", 3600 },
            { "service_name", "public tag repository" },
            { "hyd_version", "0.8.0" },
            { "hashes", 206154409 },
            { "sha256_hashes", 206154408 },
            { "legacy_hashes", 1 },
            { "tags", 54975491 },
            { "mappings", 4181606107 },
            { "siblings", 590965 },
            { "parents", 41873 },
            { "delta_records", 0 },
            { "delta_hashes", 0 },
            { "compaction", {
                { "threshold_mb", 512 },
                { "threshold_bytes", 536870912 },
                { "delta_bytes", 187695104 },
                { "percent", 34.96 },
                { "last_compacted_at", now - 7200 },
            } },
            { "features", {
                { "tag_counts", {
                    { "enabled", true },
                    { "ready", true },
                    { "bytes", 692060160 },
                    { "counts_bytes", 230686720 },
                    { "lookup_bytes", 461373440 },
                    { "defined_tags", 54975491 },
                    { "as_of", now - 100 },
                    { "delta_applied", true },
                } },
                { "tag_hashes", {
                    { "enabled", true },
                    { "ready", true },
                    { "bytes", 19327352832ull },
                    { "postings_bytes", 18253611008ull },
                    { "hash_index_bytes", 1073741824ull },
                    { "as_of", now - 100 },
                } },
            } },
        };

        const auto stats = render_stats(health, nullptr, "http://127.0.0.1:45869");
        assert(stats.find("206.15 million (206,154,408)") != std::string::npos);
        assert(stats.find("54.98 million (54,975,491)") != std::string::npos);
        assert(stats.find("4.18 billion (4,181,606,107)") != std::string::npos);
        assert(stats.find("590,965") != std::string::npos);
        assert(stats.find("41,873") != std::string::npos);
        assert(stats.find("ready") != std::string::npos);
        assert(stats.find("PTR update due") != std::string::npos);
        assert(stats.find("Next check") != std::string::npos);
        assert(stats.find("Expected applied") != std::string::npos);
        assert(stats.find("Delta size") != std::string::npos);
        assert(stats.find("179.00 MiB / 512.00 MiB (35%)") != std::string::npos);
        assert(stats.find("Compacted") != std::string::npos);
        assert(stats.find("ready, 660.00 MiB, 54.98M tags, delta applied") != std::string::npos);
        assert(stats.find("ready, 18.00 GiB") != std::string::npos);
        assert(stats.find("expected applied assumes") == std::string::npos);
        assert(stats.find("counts.bin") != std::string::npos);
        assert(stats.find("tag_lookup.bin") != std::string::npos);
        assert(stats.find("tag_postings.bin") != std::string::npos);
        assert(stats.find("hash_index.bin") != std::string::npos);
    }

    {
        // Stats rendering: older daemon without the new health fields.
        const nlohmann::json old_health = {
            { "built", true },
            { "store_open", true },
            { "next_index", 10 },
            { "hashes", 1000000 },
            { "mappings", 2000000 },
            { "tags", 3000000 },
        };
        const nlohmann::json api_version = { { "hyd_version", "0.3.0" } };

        const auto stats = render_stats(
            old_health, &api_version, "http://127.0.0.1:45869");
        assert(stats.find("1.00 million (1,000,000)") != std::string::npos);
        assert(stats.find("0.3.0") != std::string::npos);
        assert(stats.find("some fields are unavailable") != std::string::npos);
        assert(stats.find("Expected applied") == std::string::npos);
    }

    {
        // Stats rendering: an active initial build.
        const nlohmann::json building = {
            { "built", false },
            { "store_open", false },
            { "build", {
                { "active", true },
                { "phase", "partitions" },
                { "partition", 2 },
                { "partitions", 16 },
                { "files_done", 1234 },
                { "files_total", 19343 },
                { "bytes_done", 123456789 },
                { "bytes_total", 17000000000ull },
                { "hashes", 100000 },
                { "mappings", 3456789 },
                { "elapsed_seconds", 200 },
                { "phase_elapsed_seconds", 150 },
                { "eta_seconds", 1800 },
            } },
        };

        const auto stats = render_stats(
            building, nullptr, "http://127.0.0.1:45869");
        assert(stats.find("building initial store") != std::string::npos);
        assert(stats.find("partitions 2/16") != std::string::npos);
        assert(stats.find("1,234 / 19,343") != std::string::npos);
        assert(stats.find("6.4%") != std::string::npos);
        assert(stats.find("Build ETA") != std::string::npos);
        assert(stats.find("Build mapped") != std::string::npos);
        assert(stats.find("3,456,789") != std::string::npos);
    }

    {
        // Stats rendering: an empty or mostly-unavailable daemon must not throw.
        const auto stats = render_stats(
            nlohmann::json::object(), nullptr, "http://127.0.0.1:45869");
        assert(stats.find("building initial store") != std::string::npos);
    }

    {
        // zlib round-trip used by the repository metadata relay.
        const std::string text = "metadata relay round trip";
        Bytes compressed;
        Bytes inflated;
        std::string compression_error;
        assert(zlib_deflate(
            std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(text.data()), text.size()),
            compressed, compression_error));
        assert(zlib_inflate(compressed, inflated, compression_error));
        assert(std::string(inflated.begin(), inflated.end()) == text);
    }

    {
        const auto decoded = percent_decode("a%20b%2Fc+d");
        assert(decoded == "a b/c d");
    }

    {
        assert(parse_u64("0") == 0);
        assert(parse_u64("18446744073709551615").has_value());
        assert(!parse_u64("18446744073709551616").has_value());
        assert(parse_i64("-5") == -5);
    }

    {
        DeltaData data;
        data.init(4);
        assert(data.hashes_by_partition.size() == 4);
        assert(pair_key(1, 2) == ((1ull << 32) | 2));
    }

    {
        const auto directory = std::filesystem::temp_directory_path()
            / ("hyd-log-test-" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        std::filesystem::create_directories(directory);

        const auto path = directory / "hyd.log";
        std::string log_error;
        log_set_level(LogLevel::info);
        assert(log_init_file(path.string(), 2000, 2, true, log_error));
        for (int i = 0; i < 200; ++i)
        {
            log_message(LogLevel::info, std::string(100, 'x') + std::to_string(i));
        }
        log_close_file();

        assert(std::filesystem::exists(path));
        assert(std::filesystem::exists(directory / "hyd.log.1.gz"));
        assert(std::filesystem::exists(directory / "hyd.log.2.gz"));
        assert(!std::filesystem::exists(directory / "hyd.log.3.gz"));

        std::ifstream gzip(directory / "hyd.log.1.gz", std::ios::binary);
        unsigned char magic[2] = {};
        gzip.read(reinterpret_cast<char*>(magic), sizeof(magic));
        assert(magic[0] == 0x1f && magic[1] == 0x8b);

        std::filesystem::remove_all(directory, ec);
        log_set_level(LogLevel::warn);
    }

    std::cout << "ok\n";
    return 0;
}
