// SPDX-License-Identifier: AGPL-3.0-only
//
// See appinfo_vdf.hpp for design notes and file format.

#include "appinfo_vdf.hpp"
#include "appinfo_provision.hpp"

#include "../ascii.hpp"
#include "../config.hpp"
#include "../globals.hpp"
#include "../log.hpp"
#include "../sha1.hpp"
#include "../utils/atomic_file.hpp"
#include "../utils/process_lock.hpp"

#include "appinfo_text.hpp"
#include "base64/base64.hpp"
#include "hotreload_state.hpp"
#include "kvtext.hpp"
#include "provision_cache.hpp"
#include "synthmark.hpp"
#include "yaml-cpp/yaml.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <ctime>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace AppInfoVdf
{

namespace
{

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

constexpr uint32_t MAGIC_V41 = 0x07564429;
constexpr uint32_t MAGIC_V42 = 0x0756442A;
constexpr uint32_t UNIVERSE_PUBLIC = 1;
constexpr uint32_t SHARD_COUNT_V42 = 256;
constexpr size_t V42_HEADER_BYTES = 44;
constexpr size_t V42_META_FIXED_BYTES = 37;
constexpr size_t V42_SUMMARY_MIN_BYTES = 27;

bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
	{
		if (Ascii::toLower(static_cast<unsigned char>(a[i])) !=
		    Ascii::toLower(static_cast<unsigned char>(b[i])))
			return false;
	}
	return true;
}

uint32_t crc32IEEE(const uint8_t* data, size_t len) noexcept
{
	static const std::array<uint32_t, 256> table = [] {
		std::array<uint32_t, 256> t{};
		for (uint32_t i = 0; i < 256; ++i)
		{
			uint32_t c = i;
			for (int bit = 0; bit < 8; ++bit)
				c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
			t[i] = c;
		}
		return t;
	}();

	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < len; ++i)
		crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
	return crc ^ 0xFFFFFFFFu;
}

uint32_t shardIndexForApp(uint32_t appid) noexcept
{
	uint32_t h = appid;
	h ^= h >> 16;
	h *= 0x85EBCA6Bu;
	h ^= h >> 13;
	h *= 0xC2B2AE35u;
	h ^= h >> 16;
	return h & 0xFFu;
}

std::string stripTrailingSlashes(const std::string& path)
{
	size_t end = path.size();
	while (end > 1 && path[end - 1] == '/') --end;
	return path.substr(0, end);
}

bool isShardedDir(const std::string& path)
{
	std::error_code ec;
	return std::filesystem::is_directory(path, ec) && !ec;
}

std::string shardFilePath(const std::string& dir, uint32_t shard)
{
	char suffix[32];
	std::snprintf(suffix, sizeof(suffix), "/appinfo_%02x.vdf", shard & 0xFFu);
	return stripTrailingSlashes(dir) + suffix;
}

#ifdef APPINFO_VDF_TESTING
std::function<void()>& beforeScopedPublishHook()
{
	static std::function<void()> hook;
	return hook;
}
#endif

bool parsePicsBufferName(const std::string& name, uint32_t& appId)
{
	constexpr std::string_view prefix = "picsbuffer_";
	constexpr std::string_view suffix = ".yaml";
	if (name.size() <= prefix.size() + suffix.size()) return false;
	if (name.compare(0, prefix.size(), prefix) != 0) return false;
	if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
		return false;

	const char* first = name.data() + prefix.size();
	const char* last = name.data() + name.size() - suffix.size();
	uint32_t parsed = 0;
	const auto result = std::from_chars(first, last, parsed);
	if (result.ec != std::errc{} || result.ptr != last) return false;
	appId = parsed;
	return true;
}

// KV1 binary node types.
namespace KV
{
	constexpr uint8_t ChildObject     = 0;
	constexpr uint8_t String          = 1;
	constexpr uint8_t Int32           = 2;
	constexpr uint8_t Float32         = 3;
	constexpr uint8_t Pointer         = 4;
	constexpr uint8_t WideString      = 5;
	constexpr uint8_t Color           = 6;
	constexpr uint8_t UInt64          = 7;
	constexpr uint8_t End             = 8;
	constexpr uint8_t Int64           = 10;
	constexpr uint8_t AlternateEnd    = 11;
}

// ---------------------------------------------------------------------------
// Little-endian byte primitives
// ---------------------------------------------------------------------------

template <typename T>
T readLE(const uint8_t* p)
{
	T v;
	std::memcpy(&v, p, sizeof(T));
	return v;
}

template <typename T>
void writeLE(std::vector<uint8_t>& out, T v)
{
	const auto* p = reinterpret_cast<const uint8_t*>(&v);
	out.insert(out.end(), p, p + sizeof(T));
}

void writeBytes(std::vector<uint8_t>& out, const void* data, size_t n)
{
	const auto* p = static_cast<const uint8_t*>(data);
	out.insert(out.end(), p, p + n);
}

// ---------------------------------------------------------------------------
// Parsed-file representation
// ---------------------------------------------------------------------------

struct AppEntry
{
	uint32_t appid           = 0;
	uint32_t info_state      = 2;     // normal
	uint32_t last_updated    = 0;
	uint64_t pics_token      = 0;
	uint8_t  sha[20]         = {0};
	uint32_t change_number   = 0;
	uint8_t  binary_hash[20] = {0};
	std::vector<uint8_t> binary_vdf;  // v41/v42-indexed (keys are u32 indices)
	uint8_t  v42_public_only = 0;     // v42 entry metadata byte +0x10
	std::vector<uint8_t> v42_summary; // v42 AppInfoSummary_t (meta +0x25..)
};

struct AppInfoFile
{
	uint32_t universe   = UNIVERSE_PUBLIC;
	bool     isV42      = false;
	uint32_t shardIndex = 0;

	std::vector<AppEntry> apps;

	// String table (in original order; index 0 == strings[0]).
	std::vector<std::string> strings;
	std::unordered_map<std::string, uint32_t> stringIndex;

	uint32_t internStringIndex(const std::string& s)
	{
		auto it = stringIndex.find(s);
		if (it != stringIndex.end()) return it->second;
		const auto idx = static_cast<uint32_t>(strings.size());
		strings.push_back(s);
		stringIndex.emplace(s, idx);
		return idx;
	}
};

// ---------------------------------------------------------------------------
// Parse v41 file
// ---------------------------------------------------------------------------

bool readV41(const std::string& path, AppInfoFile& out, std::string& err)
{
	std::ifstream ifs(path, std::ios::binary | std::ios::ate);
	if (!ifs.is_open())
	{
		err = "cannot open " + path;
		return false;
	}
	const auto fileSize = static_cast<size_t>(ifs.tellg());
	ifs.seekg(0, std::ios::beg);
	std::vector<uint8_t> buf(fileSize);
	ifs.read(reinterpret_cast<char*>(buf.data()),
	         static_cast<std::streamsize>(fileSize));
	if (!ifs.good() || static_cast<size_t>(ifs.gcount()) != fileSize)
	{
		err = "short read";
		return false;
	}

	// Header: u32 magic, u32 universe, i64 string_table_offset
	if (fileSize < 16)
	{
		err = "file too small";
		return false;
	}
	const uint32_t magic = readLE<uint32_t>(buf.data());
	if (magic != MAGIC_V41)
	{
		err = "unsupported magic (only v41 supported)";
		return false;
	}
	out.universe = readLE<uint32_t>(buf.data() + 4);
	const auto stringTableOffset =
	    static_cast<size_t>(readLE<int64_t>(buf.data() + 8));
	if (stringTableOffset < 16 || stringTableOffset > fileSize)
	{
		err = "string table offset out of range";
		return false;
	}

	// Parse string table first (the binary VDF blobs reference it by index).
	{
		const uint8_t* p = buf.data() + stringTableOffset;
		const uint8_t* end = buf.data() + fileSize;
		if (end - p < 4) { err = "string table truncated"; return false; }
		const uint32_t count = readLE<uint32_t>(p);
		p += 4;
		out.strings.reserve(count);
		out.stringIndex.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			const uint8_t* nul = static_cast<const uint8_t*>(
			    std::memchr(p, 0, static_cast<size_t>(end - p)));
			if (!nul) { err = "string table missing terminator"; return false; }
			std::string s(reinterpret_cast<const char*>(p),
			              static_cast<size_t>(nul - p));
			out.stringIndex.emplace(s, i);
			out.strings.push_back(std::move(s));
			p = nul + 1;
		}
	}

	// Parse apps[] until appid == 0.
	{
		size_t pos = 16;
		while (pos < stringTableOffset)
		{
			if (stringTableOffset - pos < 4)
			{
				err = "truncated before footer";
				return false;
			}
			const uint32_t appid = readLE<uint32_t>(buf.data() + pos);
			pos += 4;
			if (appid == 0) break;

			if (stringTableOffset - pos < 4)
			{
				err = "truncated entry header";
				return false;
			}
			const uint32_t entrySize = readLE<uint32_t>(buf.data() + pos);
			pos += 4;
			if (entrySize > stringTableOffset - pos)
			{
				err = "entry size exceeds remaining bytes";
				return false;
			}
			const size_t entryEnd = pos + entrySize;
			// Header inside entry: info_state, last_updated, token, sha,
			// change_number, binary_hash = 4+4+8+20+4+20 = 60 bytes.
			constexpr size_t headerBytes = 60;
			if (entrySize < headerBytes)
			{
				err = "entry header smaller than expected";
				return false;
			}
			AppEntry e;
			e.appid         = appid;
			e.info_state    = readLE<uint32_t>(buf.data() + pos);     pos += 4;
			e.last_updated  = readLE<uint32_t>(buf.data() + pos);     pos += 4;
			e.pics_token    = readLE<uint64_t>(buf.data() + pos);     pos += 8;
			std::memcpy(e.sha, buf.data() + pos, 20);                  pos += 20;
			e.change_number = readLE<uint32_t>(buf.data() + pos);     pos += 4;
			std::memcpy(e.binary_hash, buf.data() + pos, 20);          pos += 20;

			const size_t vdfBytes = entryEnd - pos;
			e.binary_vdf.assign(buf.data() + pos, buf.data() + pos + vdfBytes);
			pos = entryEnd;
			out.apps.push_back(std::move(e));
		}
	}

	return true;
}

// ---------------------------------------------------------------------------
// Parse v42 sharded file (appcache/appinfo/appinfo_%02x.vdf)
// ---------------------------------------------------------------------------

bool readV42(const std::string& path, uint32_t expectedShard,
             AppInfoFile& out, std::string& err)
{
	out = AppInfoFile{};
	out.isV42 = true;
	out.shardIndex = expectedShard;

	std::ifstream ifs(path, std::ios::binary | std::ios::ate);
	if (!ifs.is_open())
	{
		err = "cannot open " + path;
		return false;
	}
	const auto fileSize = static_cast<size_t>(ifs.tellg());
	ifs.seekg(0, std::ios::beg);
	std::vector<uint8_t> buf(fileSize);
	ifs.read(reinterpret_cast<char*>(buf.data()),
	         static_cast<std::streamsize>(fileSize));
	if (!ifs.good() || static_cast<size_t>(ifs.gcount()) != fileSize)
	{
		err = "short read";
		return false;
	}

	if (fileSize < V42_HEADER_BYTES)
	{
		err = "v42 shard too small";
		return false;
	}

	const uint32_t magic           = readLE<uint32_t>(buf.data() + 0x00);
	const uint32_t universe        = readLE<uint32_t>(buf.data() + 0x04);
	const uint32_t shardIdx        = readLE<uint32_t>(buf.data() + 0x08);
	const uint32_t numShards       = readLE<uint32_t>(buf.data() + 0x0C);
	const uint32_t appCount        = readLE<uint32_t>(buf.data() + 0x10);
	const uint32_t entriesSize     = readLE<uint32_t>(buf.data() + 0x14);
	const uint32_t stringCount     = readLE<uint32_t>(buf.data() + 0x18);
	const uint32_t stringTableSize = readLE<uint32_t>(buf.data() + 0x1C);
	const uint32_t kvDataSize      = readLE<uint32_t>(buf.data() + 0x20);
	const uint32_t payloadCrc      = readLE<uint32_t>(buf.data() + 0x24);
	const uint32_t headerCrc       = readLE<uint32_t>(buf.data() + 0x28);

	if (magic != MAGIC_V42)
	{
		err = "unsupported shard magic (expected v42)";
		return false;
	}
	if (numShards != SHARD_COUNT_V42)
	{
		err = "unexpected v42 shard count";
		return false;
	}
	if (shardIdx != expectedShard)
	{
		err = "v42 shard index mismatch";
		return false;
	}
	if (crc32IEEE(buf.data(), 40) != headerCrc)
	{
		err = "v42 header CRC32 mismatch";
		return false;
	}

	const uint64_t expectedTotal =
		static_cast<uint64_t>(V42_HEADER_BYTES) +
		static_cast<uint64_t>(entriesSize) +
		static_cast<uint64_t>(stringTableSize) +
		static_cast<uint64_t>(kvDataSize);
	if (expectedTotal != static_cast<uint64_t>(fileSize))
	{
		err = "v42 shard size does not match header sections";
		return false;
	}

	const size_t payloadBytes =
		static_cast<size_t>(entriesSize) + static_cast<size_t>(stringTableSize);
	if (crc32IEEE(buf.data() + V42_HEADER_BYTES, payloadBytes) != payloadCrc)
	{
		err = "v42 payload CRC32 mismatch";
		return false;
	}

	out.universe = universe;

	// String table (no count prefix; count comes from header).
	const size_t stringBase = V42_HEADER_BYTES + static_cast<size_t>(entriesSize);
	const size_t kvBase = stringBase + static_cast<size_t>(stringTableSize);
	{
		const uint8_t* p = buf.data() + stringBase;
		const uint8_t* end = buf.data() + kvBase;
		out.strings.reserve(stringCount);
		out.stringIndex.reserve(stringCount);
		for (uint32_t i = 0; i < stringCount; ++i)
		{
			const uint8_t* nul = static_cast<const uint8_t*>(
				std::memchr(p, 0, static_cast<size_t>(end - p)));
			if (!nul)
			{
				err = "v42 string table missing terminator";
				return false;
			}
			std::string s(reinterpret_cast<const char*>(p),
			              static_cast<size_t>(nul - p));
			out.stringIndex.emplace(s, i);
			out.strings.push_back(std::move(s));
			p = nul + 1;
		}
		if (p != end)
		{
			err = "v42 string table trailing bytes";
			return false;
		}
	}

	// Entries table
	{
		size_t pos = V42_HEADER_BYTES;
		const size_t entriesEnd = stringBase;
		out.apps.reserve(appCount);
		for (uint32_t i = 0; i < appCount; ++i)
		{
			if (entriesEnd - pos < 16)
			{
				err = "v42 entry header truncated";
				return false;
			}
			const uint32_t appid    = readLE<uint32_t>(buf.data() + pos + 0);
			const uint32_t kvOffset = readLE<uint32_t>(buf.data() + pos + 4);
			const uint32_t kvSize   = readLE<uint32_t>(buf.data() + pos + 8);
			const uint32_t metaSize = readLE<uint32_t>(buf.data() + pos + 12);
			pos += 16;

			if (metaSize < V42_META_FIXED_BYTES + V42_SUMMARY_MIN_BYTES ||
			    metaSize > entriesEnd - pos)
			{
				err = "v42 entry metadata truncated or too small";
				return false;
			}
			if (kvSize < 20 ||
			    static_cast<uint64_t>(kvOffset) + static_cast<uint64_t>(kvSize) >
			        static_cast<uint64_t>(kvDataSize))
			{
				err = "v42 entry KV slice out of range";
				return false;
			}

			const uint8_t* meta = buf.data() + pos;
			pos += metaSize;

			AppEntry e;
			e.appid           = appid;
			e.change_number   = readLE<uint32_t>(meta + 0);
			e.last_updated    = readLE<uint32_t>(meta + 4);
			e.pics_token      = readLE<uint64_t>(meta + 8);
			e.v42_public_only = meta[16];
			e.info_state      = (e.v42_public_only == 0) ? 2u : 1u;
			std::memcpy(e.sha, meta + 17, 20);
			e.v42_summary.assign(meta + V42_META_FIXED_BYTES, meta + metaSize);

			const uint8_t* kvPtr = buf.data() + kvBase + kvOffset;
			std::memcpy(e.binary_hash, kvPtr, 20);
			e.binary_vdf.assign(kvPtr + 20, kvPtr + kvSize);

			out.apps.push_back(std::move(e));
		}
		if (pos != entriesEnd)
		{
			err = "v42 entry table trailing bytes";
			return false;
		}
	}

	return true;
}

// ---------------------------------------------------------------------------
// V42 AppInfoSummary_t builder (mirrors Steam CAppInfoCache summary builder)
// ---------------------------------------------------------------------------

uint32_t parseAppTypeEnum(std::string_view s) noexcept
{
	if (equalsIgnoreCaseAscii(s, "game"))        return 0x00000001u;
	if (equalsIgnoreCaseAscii(s, "application")) return 0x00000002u;
	if (equalsIgnoreCaseAscii(s, "tool"))        return 0x00000004u;
	if (equalsIgnoreCaseAscii(s, "demo"))        return 0x00000008u;
	if (equalsIgnoreCaseAscii(s, "media"))       return 0x00000010u;
	if (equalsIgnoreCaseAscii(s, "dlc"))         return 0x00000020u;
	if (equalsIgnoreCaseAscii(s, "guide"))       return 0x00000040u;
	if (equalsIgnoreCaseAscii(s, "driver"))      return 0x00000080u;
	if (equalsIgnoreCaseAscii(s, "config"))      return 0x00000100u;
	if (equalsIgnoreCaseAscii(s, "hardware"))    return 0x00000200u;
	if (equalsIgnoreCaseAscii(s, "franchise"))   return 0x00000400u;
	if (equalsIgnoreCaseAscii(s, "video"))       return 0x00000800u;
	if (equalsIgnoreCaseAscii(s, "plugin"))      return 0x00001000u;
	if (equalsIgnoreCaseAscii(s, "music"))       return 0x00002000u;
	if (equalsIgnoreCaseAscii(s, "series"))      return 0x00004000u;
	if (equalsIgnoreCaseAscii(s, "comic"))       return 0x00008000u;
	if (equalsIgnoreCaseAscii(s, "beta"))        return 0x00010000u;
	if (equalsIgnoreCaseAscii(s, "shortcut"))    return 0x40000000u;
	return 0u;
}

int32_t parseReleaseStateEnum(std::string_view s) noexcept
{
	if (equalsIgnoreCaseAscii(s, "unknown"))     return 0;
	if (equalsIgnoreCaseAscii(s, "unavailable")) return 1;
	if (equalsIgnoreCaseAscii(s, "prerelease"))  return 2;
	if (equalsIgnoreCaseAscii(s, "preloadonly")) return 3;
	if (equalsIgnoreCaseAscii(s, "released"))    return 4;
	if (equalsIgnoreCaseAscii(s, "disabled"))    return 5;
	return 0;
}

int32_t parseDecimalAtoi(const std::string& s) noexcept
{
	if (s.empty()) return 0;
	return static_cast<int32_t>(std::strtoll(s.c_str(), nullptr, 10));
}

bool skipKvTextObject(KvText::Lexer& lex, unsigned int depth = 0)
{
	if (depth > 128) return false;
	std::string tok;
	while (true)
	{
		const auto t = lex.next(tok);
		if (t == KvText::Lexer::Tok::CloseBrace) return true;
		if (t == KvText::Lexer::Tok::End || t == KvText::Lexer::Tok::Invalid)
			return false;
		if (t != KvText::Lexer::Tok::String) return false;
		const auto vt = lex.next(tok);
		if (vt == KvText::Lexer::Tok::String) continue;
		if (vt == KvText::Lexer::Tok::OpenBrace)
		{
			if (!skipKvTextObject(lex, depth + 1)) return false;
			continue;
		}
		return false;
	}
}

std::vector<uint8_t> buildV42Summary(uint32_t appid, const std::string& wire)
{
	bool hasCommon = false;
	bool hasType = false;
	bool hasParent = false;
	bool hasExfgls = false;
	bool hasReleaseState = false;
	bool hasReleaseStateOverride = false;
	bool hasReleaseStateSteamChina = false;
	bool hasOverrideCountries = false;
	bool hasOverrideInverse = false;

	std::string typeStr;
	std::string parentStr;
	std::string exfglsStr;
	std::string releaseStateStr;
	std::string releaseStateOverrideStr;
	std::string releaseStateSteamChinaStr;
	std::string overrideCountries;
	std::string overrideInverseStr;
	std::vector<uint32_t> additionalApps;

	KvText::Lexer lex(KvText::trimmed(wire));
	std::string tok;
	if (lex.next(tok) == KvText::Lexer::Tok::String &&
	    equalsIgnoreCaseAscii(tok, "appinfo") &&
	    lex.next(tok) == KvText::Lexer::Tok::OpenBrace)
	{
		std::string key;
		while (true)
		{
			const auto kt = lex.next(key);
			if (kt == KvText::Lexer::Tok::CloseBrace ||
			    kt == KvText::Lexer::Tok::End ||
			    kt == KvText::Lexer::Tok::Invalid)
				break;
			if (kt != KvText::Lexer::Tok::String) break;

			std::string val;
			const auto vt = lex.next(val);
			if (vt == KvText::Lexer::Tok::String) continue;
			if (vt != KvText::Lexer::Tok::OpenBrace) break;

			if (!hasCommon && equalsIgnoreCaseAscii(key, "common"))
			{
				hasCommon = true;
				std::string ck;
				while (true)
				{
					const auto ckt = lex.next(ck);
					if (ckt == KvText::Lexer::Tok::CloseBrace ||
					    ckt == KvText::Lexer::Tok::End ||
					    ckt == KvText::Lexer::Tok::Invalid)
						break;
					if (ckt != KvText::Lexer::Tok::String) break;
					std::string cv;
					const auto cvt = lex.next(cv);
					if (cvt == KvText::Lexer::Tok::OpenBrace)
					{
						if (!skipKvTextObject(lex, 1)) break;
						continue;
					}
					if (cvt != KvText::Lexer::Tok::String) break;

					if (!hasType && equalsIgnoreCaseAscii(ck, "type"))
					{
						hasType = true;
						typeStr = std::move(cv);
					}
					else if (!hasParent && equalsIgnoreCaseAscii(ck, "parent"))
					{
						hasParent = true;
						parentStr = std::move(cv);
					}
					else if (!hasExfgls && equalsIgnoreCaseAscii(ck, "exfgls"))
					{
						hasExfgls = true;
						exfglsStr = std::move(cv);
					}
					else if (!hasReleaseState &&
					         equalsIgnoreCaseAscii(ck, "releasestate"))
					{
						hasReleaseState = true;
						releaseStateStr = std::move(cv);
					}
					else if (!hasReleaseStateOverride &&
					         equalsIgnoreCaseAscii(ck, "releasestateoverride"))
					{
						hasReleaseStateOverride = true;
						releaseStateOverrideStr = std::move(cv);
					}
					else if (!hasReleaseStateSteamChina &&
					         equalsIgnoreCaseAscii(ck, "releasestatesteamchina"))
					{
						hasReleaseStateSteamChina = true;
						releaseStateSteamChinaStr = std::move(cv);
					}
					else if (!hasOverrideCountries &&
					         equalsIgnoreCaseAscii(ck, "releasestateoverridecountries"))
					{
						hasOverrideCountries = true;
						overrideCountries = std::move(cv);
					}
					else if (!hasOverrideInverse &&
					         equalsIgnoreCaseAscii(ck, "releasestateoverrideinverse"))
					{
						hasOverrideInverse = true;
						overrideInverseStr = std::move(cv);
					}
				}
			}
			else if (equalsIgnoreCaseAscii(key, "extended"))
			{
				bool seenAdditional = false;
				std::string ek;
				while (true)
				{
					const auto ekt = lex.next(ek);
					if (ekt == KvText::Lexer::Tok::CloseBrace ||
					    ekt == KvText::Lexer::Tok::End ||
					    ekt == KvText::Lexer::Tok::Invalid)
						break;
					if (ekt != KvText::Lexer::Tok::String) break;
					std::string ev;
					const auto evt = lex.next(ev);
					if (evt == KvText::Lexer::Tok::String) continue;
					if (evt != KvText::Lexer::Tok::OpenBrace) break;

					if (!seenAdditional &&
					    equalsIgnoreCaseAscii(ek, "additionalcontentforapps"))
					{
						seenAdditional = true;
						std::string ak;
						while (true)
						{
							const auto akt = lex.next(ak);
							if (akt == KvText::Lexer::Tok::CloseBrace ||
							    akt == KvText::Lexer::Tok::End ||
							    akt == KvText::Lexer::Tok::Invalid)
								break;
							if (akt != KvText::Lexer::Tok::String) break;
							const uint32_t parsedId =
								static_cast<uint32_t>(parseDecimalAtoi(ak));
							if (parsedId != 0 && parsedId != appid)
								additionalApps.push_back(parsedId);
							std::string av;
							const auto avt = lex.next(av);
							if (avt == KvText::Lexer::Tok::OpenBrace)
							{
								if (!skipKvTextObject(lex, 2)) break;
							}
							else if (avt != KvText::Lexer::Tok::String)
							{
								break;
							}
						}
					}
					else
					{
						if (!skipKvTextObject(lex, 1)) break;
					}
				}
			}
			else
			{
				if (!skipKvTextObject(lex, 0)) break;
			}
		}
	}

	uint32_t appType = 0;
	uint32_t parentAppId = 0;
	uint8_t exfgls = 0;
	int32_t releaseState = 0;
	int32_t releaseStateOverride = 0;
	int32_t releaseStateSteamChina = 0;
	uint8_t overrideInverse = 0;
	std::string countries;

	if (hasCommon)
	{
		appType = hasType ? parseAppTypeEnum(typeStr) : 0u;
		parentAppId = hasParent
			? static_cast<uint32_t>(parseDecimalAtoi(parentStr)) : 0u;
		exfgls = (hasExfgls && parseDecimalAtoi(exfglsStr) != 0) ? 1u : 0u;

		releaseState = hasReleaseState
			? parseReleaseStateEnum(releaseStateStr) : 4; // "released"
		releaseStateOverride = hasReleaseStateOverride
			? parseReleaseStateEnum(releaseStateOverrideStr) : 0; // "unknown"
		const int32_t steamChinaDefault = (appType == 0x100u) ? releaseState : 1;
		releaseStateSteamChina = hasReleaseStateSteamChina
			? parseReleaseStateEnum(releaseStateSteamChinaStr)
			: steamChinaDefault;

		if (releaseStateOverride != releaseState && releaseStateOverride != 0)
		{
			if (!overrideCountries.empty())
			{
				countries = std::move(overrideCountries);
				overrideInverse =
					(hasOverrideInverse &&
					 parseDecimalAtoi(overrideInverseStr) != 0) ? 1u : 0u;
			}
			else
			{
				releaseStateOverride = 0;
			}
		}
		else
		{
			releaseStateOverride = 0;
		}
	}

	std::vector<uint8_t> out;
	out.reserve(V42_SUMMARY_MIN_BYTES + additionalApps.size() * 4 + countries.size());
	writeLE<uint32_t>(out, appType);
	writeLE<uint32_t>(out, parentAppId);
	out.push_back(exfgls);
	writeLE<uint32_t>(out, static_cast<uint32_t>(additionalApps.size()));
	for (const uint32_t id : additionalApps)
		writeLE<uint32_t>(out, id);
	writeLE<int32_t>(out, releaseState);
	writeLE<int32_t>(out, releaseStateOverride);
	writeLE<int32_t>(out, releaseStateSteamChina);
	out.push_back(overrideInverse);
	writeBytes(out, countries.data(), countries.size());
	out.push_back(0);
	return out;
}

// ---------------------------------------------------------------------------
// Text KeyValues1 -> v41-indexed binary KV
//
// PICS responses deliver KeyValues in *text* format (quoted strings,
// {} blocks, whitespace).  We tokenize the text and emit binary KV1 with
// keys as string-table indices (lexer: kvtext.hpp).
// ---------------------------------------------------------------------------

// Try to encode a value as Int32 if it parses cleanly; otherwise emit String.
// PICS appinfo text doesn't tag types, so we mirror what Steam does: read
// every leaf as a string.  The binary KV reader still accepts strings even
// when downstream code expects an int — Steam's appinfo schema uses strings
// pervasively (e.g. depot ids, gid).  Emitting everything as String is the
// safe choice and matches what we see in the original v41 appinfo.vdf:
// numeric-looking values stored as cstrings.
void emitString(std::vector<uint8_t>& out, AppInfoFile& f,
                const std::string& key, const std::string& val)
{
	const uint32_t idx = f.internStringIndex(key);
	out.push_back(KV::String);
	writeLE<uint32_t>(out, idx);
	writeBytes(out, val.data(), val.size());
	out.push_back(0);
}

bool emitObject(KvText::Lexer& lex, AppInfoFile& f,
                std::vector<uint8_t>& out, std::string& err);

// Emit a single pair starting from a key.  Caller has just read `key` as a
// string token; this consumes either another string (-> leaf) or an open
// brace (-> nested object) and writes the pair.
bool emitPair(KvText::Lexer& lex, AppInfoFile& f,
              const std::string& key, std::vector<uint8_t>& out,
              std::string& err)
{
	std::string tok;
	const auto t = lex.next(tok);
	if (t == KvText::Lexer::Tok::String)
	{
		emitString(out, f, key, tok);
		return true;
	}
	if (t == KvText::Lexer::Tok::OpenBrace)
	{
		const uint32_t idx = f.internStringIndex(key);
		out.push_back(KV::ChildObject);
		writeLE<uint32_t>(out, idx);
		if (!emitObject(lex, f, out, err)) return false;
		return true;
	}
	err = "expected value or '{' after key";
	return false;
}

bool emitObject(KvText::Lexer& lex, AppInfoFile& f,
                std::vector<uint8_t>& out, std::string& err)
{
	std::string tok;
	while (true)
	{
		const auto t = lex.next(tok);
		if (t == KvText::Lexer::Tok::CloseBrace)
		{
			out.push_back(KV::End);
			return true;
		}
		if (t == KvText::Lexer::Tok::End || t == KvText::Lexer::Tok::Invalid)
		{
			err = "unterminated object";
			return false;
		}
		if (t != KvText::Lexer::Tok::String)
		{
			err = "expected key";
			return false;
		}
		if (!emitPair(lex, f, tok, out, err)) return false;
	}
}

bool translateWireToIndexed(const std::string& wire,
                            AppInfoFile& f,
                            std::vector<uint8_t>& outVdf,
                            std::string& err)
{
	if (wire.empty()) { err = "empty wire buffer"; return false; }

	// The PICS buffer is one top-level pair, "appinfo" { ... }, ending in a
	// NUL; nothing may follow it.
	KvText::Lexer lex(KvText::trimmed(wire));
	std::string topKey;
	if (lex.next(topKey) != KvText::Lexer::Tok::String || topKey != "appinfo")
	{
		err = "wire buffer doesn't start with \"appinfo\"";
		return false;
	}

	if (!emitPair(lex, f, topKey, outVdf, err)) return false;
	std::string trailing;
	if (lex.next(trailing) != KvText::Lexer::Tok::End)
	{
		err = "data after the appinfo object";
		return false;
	}

	// Append the trailing root-level End that v41 binary KV expects.
	outVdf.push_back(KV::End);
	return true;
}

// Validate the exact subset emitted by translateWireToIndexed before it is
// allowed into appinfo.vdf.  This is intentionally strict for synthetic
// entries (ChildObject/String/End only) and deliberately does not reinterpret
// Valve's existing entries, whose binary KV payloads may use additional scalar
// types.  A bad synthetic blob is rejected before it can poison Steam's cache.
bool validateGeneratedObject(const std::vector<uint8_t>& data,
	                         const AppInfoFile& f,
	                         size_t& pos,
	                         unsigned int depth,
	                         std::string& err)
{
	if (depth > 128)
	{
		err = "generated KV nesting is too deep";
		return false;
	}

	while (pos < data.size())
	{
		const uint8_t type = data[pos++];
		if (type == KV::End) return true;
		if (type != KV::ChildObject && type != KV::String)
		{
			err = "generated KV contains an unexpected node type";
			return false;
		}
		if (data.size() - pos < sizeof(uint32_t))
		{
			err = "generated KV key index is truncated";
			return false;
		}
		const uint32_t keyIndex = readLE<uint32_t>(data.data() + pos);
		pos += sizeof(uint32_t);
		if (keyIndex >= f.strings.size())
		{
			err = "generated KV key index is outside the string table";
			return false;
		}

		if (type == KV::ChildObject)
		{
			if (!validateGeneratedObject(data, f, pos, depth + 1, err))
				return false;
			continue;
		}

		const auto* begin = data.data() + pos;
		const auto* end = data.data() + data.size();
		const auto* nul = static_cast<const uint8_t*>(
			std::memchr(begin, 0, static_cast<size_t>(end - begin)));
		if (!nul)
		{
			err = "generated KV string is not NUL-terminated";
			return false;
		}
		pos += static_cast<size_t>(nul - begin) + 1;
	}

	err = "generated KV object is missing its end marker";
	return false;
}

bool validateGeneratedVdf(const std::vector<uint8_t>& data,
	                      const AppInfoFile& f,
	                      std::string& err)
{
	if (data.empty())
	{
		err = "generated KV is empty";
		return false;
	}
	size_t pos = 0;
	if (!validateGeneratedObject(data, f, pos, 0, err)) return false;
	if (pos != data.size())
	{
		err = "generated KV has trailing bytes";
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Serialise the parsed AppInfoFile back to disk
// ---------------------------------------------------------------------------

bool serializeV41(const AppInfoFile& f, std::vector<uint8_t>& out)
{
	std::vector<uint8_t> body;
	body.reserve(2 * 1024 * 1024);

	// Apps section
	for (const auto& e : f.apps)
	{
		writeLE<uint32_t>(body, e.appid);

		// `size` placeholder; we'll patch it up after we know the body.
		const size_t sizePos = body.size();
		writeLE<uint32_t>(body, 0);
		const size_t entryStart = body.size();

		writeLE<uint32_t>(body, e.info_state);
		writeLE<uint32_t>(body, e.last_updated);
		writeLE<uint64_t>(body, e.pics_token);
		writeBytes(body, e.sha, 20);
		writeLE<uint32_t>(body, e.change_number);
		writeBytes(body, e.binary_hash, 20);
		writeBytes(body, e.binary_vdf.data(), e.binary_vdf.size());

		const uint32_t entrySize =
		    static_cast<uint32_t>(body.size() - entryStart);
		// Patch the size field in place.
		std::memcpy(body.data() + sizePos, &entrySize, 4);
	}
	// Footer
	writeLE<uint32_t>(body, 0);

	// Now we know the string table offset = 16 (header) + body.size()
	const int64_t stringTableOffset =
	    static_cast<int64_t>(16) + static_cast<int64_t>(body.size());

	// Build the final byte vector: header + body + string table
	out.clear();
	out.reserve(body.size() + 64 * 1024);
	writeLE<uint32_t>(out, MAGIC_V41);
	writeLE<uint32_t>(out, f.universe);
	writeLE<int64_t>(out, stringTableOffset);
	writeBytes(out, body.data(), body.size());

	writeLE<uint32_t>(out, static_cast<uint32_t>(f.strings.size()));
	for (const auto& s : f.strings)
	{
		writeBytes(out, s.data(), s.size());
		out.push_back(0);
	}

	return true;
}

bool writeV41(const std::string& path, const AppInfoFile& f, std::string& err)
{
	std::vector<uint8_t> out;
	if (!serializeV41(f, out)) return false;
	// Write to a unique temporary inode, fsync it, and publish with rename.
	// This also prevents two setup namespaces from sharing the old fixed
	// `appinfo.vdf.tmp` pathname.
	return AtomicFile::write(path,
		reinterpret_cast<const char*>(out.data()), out.size(), err);
}

bool serializeV42(const AppInfoFile& f, std::vector<uint8_t>& out)
{
	std::vector<size_t> order(f.apps.size());
	for (size_t i = 0; i < order.size(); ++i) order[i] = i;
	std::sort(order.begin(), order.end(),
	          [&f](size_t a, size_t b) { return f.apps[a].appid < f.apps[b].appid; });

	std::vector<uint8_t> entriesBuf;
	std::vector<uint8_t> kvBuf;
	entriesBuf.reserve(f.apps.size() * 88);
	kvBuf.reserve(f.apps.size() * 1024);

	for (const size_t idx : order)
	{
		const AppEntry& e = f.apps[idx];
		if (e.v42_summary.size() < V42_SUMMARY_MIN_BYTES)
			return false;

		const uint32_t kvOffset = static_cast<uint32_t>(kvBuf.size());
		const uint32_t kvSize = static_cast<uint32_t>(20 + e.binary_vdf.size());
		writeBytes(kvBuf, e.binary_hash, 20);
		writeBytes(kvBuf, e.binary_vdf.data(), e.binary_vdf.size());

		const uint32_t metaSize = static_cast<uint32_t>(
			V42_META_FIXED_BYTES + e.v42_summary.size());
		writeLE<uint32_t>(entriesBuf, e.appid);
		writeLE<uint32_t>(entriesBuf, kvOffset);
		writeLE<uint32_t>(entriesBuf, kvSize);
		writeLE<uint32_t>(entriesBuf, metaSize);
		writeLE<uint32_t>(entriesBuf, e.change_number);
		writeLE<uint32_t>(entriesBuf, e.last_updated);
		writeLE<uint64_t>(entriesBuf, e.pics_token);
		entriesBuf.push_back(e.v42_public_only);
		writeBytes(entriesBuf, e.sha, 20);
		writeBytes(entriesBuf, e.v42_summary.data(), e.v42_summary.size());
	}

	std::vector<uint8_t> stringsBuf;
	stringsBuf.reserve(f.strings.size() * 16);
	for (const auto& s : f.strings)
	{
		writeBytes(stringsBuf, s.data(), s.size());
		stringsBuf.push_back(0);
	}

	const uint32_t entriesSize = static_cast<uint32_t>(entriesBuf.size());
	const uint32_t stringTableSize = static_cast<uint32_t>(stringsBuf.size());
	const uint32_t kvDataSize = static_cast<uint32_t>(kvBuf.size());

	out.clear();
	out.reserve(V42_HEADER_BYTES + entriesBuf.size() + stringsBuf.size() + kvBuf.size());
	writeLE<uint32_t>(out, MAGIC_V42);
	writeLE<uint32_t>(out, f.universe);
	writeLE<uint32_t>(out, f.shardIndex);
	writeLE<uint32_t>(out, SHARD_COUNT_V42);
	writeLE<uint32_t>(out, static_cast<uint32_t>(f.apps.size()));
	writeLE<uint32_t>(out, entriesSize);
	writeLE<uint32_t>(out, static_cast<uint32_t>(f.strings.size()));
	writeLE<uint32_t>(out, stringTableSize);
	writeLE<uint32_t>(out, kvDataSize);
	writeLE<uint32_t>(out, 0u); // payload_crc32 placeholder
	writeLE<uint32_t>(out, 0u); // header_crc32 placeholder
	writeBytes(out, entriesBuf.data(), entriesBuf.size());
	writeBytes(out, stringsBuf.data(), stringsBuf.size());
	writeBytes(out, kvBuf.data(), kvBuf.size());

	const uint32_t payloadCrc = crc32IEEE(
		out.data() + V42_HEADER_BYTES,
		entriesBuf.size() + stringsBuf.size());
	std::memcpy(out.data() + 0x24, &payloadCrc, sizeof(payloadCrc));
	const uint32_t headerCrc = crc32IEEE(out.data(), 40);
	std::memcpy(out.data() + 0x28, &headerCrc, sizeof(headerCrc));
	return true;
}

bool writeV42(const std::string& path, const AppInfoFile& f, std::string& err)
{
	std::vector<uint8_t> out;
	if (!serializeV42(f, out))
	{
		err = "cannot serialize v42 shard";
		return false;
	}
	return AtomicFile::write(path,
		reinterpret_cast<const char*>(out.data()), out.size(), err);
}

// ---------------------------------------------------------------------------
// High-level inject
// ---------------------------------------------------------------------------

bool mergeAppImpl(AppInfoFile& f,
                  uint32_t appid,
                  uint32_t changeNumber,
                  const std::string& sha,
                  const std::string& wireBuffer,
                  bool& changed,
                  std::string& err)
{
	changed = false;
	if (sha.size() != 20)
	{
		err = "sha must be 20 bytes";
		return false;
	}
	if (wireBuffer.empty())
	{
		err = "wire buffer empty";
		return false;
	}

	// Idempotency: same appid + same change_number + same sha -> noop.
	for (const auto& e : f.apps)
	{
		if (e.appid == appid && e.change_number == changeNumber &&
		    std::memcmp(e.sha, sha.data(), 20) == 0)
		{
			g_pLog->debug("AppInfoVdf: app=%u already up-to-date "
			              "(change=%u), skipping\n", appid, changeNumber);
			return true;
		}
	}

	// Translate v39-wire -> v41-indexed.
	std::vector<uint8_t> indexed;
	if (!translateWireToIndexed(wireBuffer, f, indexed, err))
	{
		g_pLog->warn("AppInfoVdf: translateWireToIndexed app=%u failed: %s\n",
		             appid, err.c_str());
		return false;
	}
	if (!validateGeneratedVdf(indexed, f, err))
	{
		g_pLog->warn("AppInfoVdf: generated app=%u failed KV validation: %s\n",
		             appid, err.c_str());
		return false;
	}

	// Diagnostic: retain enough detail to correlate a rejected cache without
	// making normal startup logs look like an error stream.
	{
		std::string hex;
		for (size_t i = 0; i < std::min<size_t>(indexed.size(), 24u); ++i)
		{
			char b[4]; std::snprintf(b, sizeof(b), "%02x ", indexed[i]);
			hex += b;
		}
		const uint32_t idxAppinfo = !indexed.empty() && indexed.size() >= 5
		    ? *reinterpret_cast<const uint32_t*>(indexed.data() + 1) : 0u;
		g_pLog->debug("AppInfoVdf: indexed blob app=%u: %s "
		             "(appinfo idx=%u, table size=%zu, wire %zu->indexed %zu)\n",
		             appid, hex.c_str(), idxAppinfo, f.strings.size(),
		             wireBuffer.size(), indexed.size());
	}

	// Build the new entry.
	AppEntry ne;
	ne.appid           = appid;
	ne.info_state      = 2;  // normal
	ne.last_updated    = 0;
	ne.pics_token      = 0;
	ne.v42_public_only = 0;
	std::memcpy(ne.sha, sha.data(), 20);
	ne.change_number = changeNumber;
	Sha1::digest(indexed.data(), indexed.size(), ne.binary_hash);
	ne.binary_vdf    = std::move(indexed);
	if (f.isV42)
	{
		ne.v42_summary = buildV42Summary(appid, wireBuffer);
	}

	// Replace existing entry by appid, or append.
	bool replaced = false;
	for (auto& e : f.apps)
	{
		if (e.appid == appid)
		{
			e = std::move(ne);
			replaced = true;
			break;
		}
	}
	if (!replaced)
	{
		f.apps.push_back(std::move(ne));
	}
	changed = true;

	g_pLog->debug("AppInfoVdf: injected app=%u change=%u (%s)\n",
	              appid, changeNumber, replaced ? "replaced" : "appended");
	return true;
}

// ---------------------------------------------------------------------------
// Cache loading helpers (mirror feats/pics.cpp)
// ---------------------------------------------------------------------------

struct CachedBuffer
{
	uint32_t    appid          = 0;
	uint32_t    change_number  = 0;
	std::string sha;     // 20 bytes
	std::string buffer;  // raw v39-inline binary VDF
};

bool loadCachedBuffer(const std::string& metaPath, uint32_t expectedAppId,
                      CachedBuffer& out,
                      std::string& err)
{
	try
	{
		if (!AppInfoProvision::cacheMarkerAllowsRead(expectedAppId))
		{
			err = "cache read invalidated or synthetic marker state is inconsistent";
			return false;
		}
		auto node = YAML::LoadFile(metaPath);
		out.appid         = node["appid"].as<uint32_t>();
		out.change_number = node["change_number"].as<uint32_t>();
		out.sha           = std::string(
		    base64::from_base64(node["sha_b64"].as<std::string>()));
		const auto wireSize = node["wire_size"].as<size_t>();
		const bool markerPresent = SynthMark::isMarked(
		    std::filesystem::path(metaPath).parent_path().string(), expectedAppId);
		const YAML::Node syntheticNode = node["synthetic"];
		const bool hasSyntheticMetadata = syntheticNode.IsDefined();
		const bool synthetic = hasSyntheticMetadata
		    ? syntheticNode.as<bool>()
		    : false;
		if (!AppInfoProvision::cache::syntheticMarkerStateConsistent(
		        hasSyntheticMetadata, synthetic, markerPresent))
		{
			err = "synthetic marker state is inconsistent";
			return false;
		}

		std::string bufPath = metaPath;
		const auto pos = bufPath.rfind(".yaml");
		if (pos == std::string::npos) { err = "bad meta path"; return false; }
		bufPath.replace(pos, 5, ".bin");

		std::ifstream ifs(bufPath, std::ios::binary | std::ios::ate);
		if (!ifs.is_open()) { err = "cannot open " + bufPath; return false; }
		const auto sz = static_cast<size_t>(ifs.tellg());
		if (sz != wireSize)
		{
			err = "wire_size mismatch in cache";
			return false;
		}
		ifs.seekg(0, std::ios::beg);
		out.buffer.resize(sz);
		if (!ifs.read(out.buffer.data(), static_cast<std::streamsize>(sz)))
		{
			err = "buffer read failed";
			return false;
		}

		uint8_t digest[20]{};
		Sha1::digest(out.buffer.data(), out.buffer.size(), digest);
		const bool shaMatches = out.sha.size() == sizeof(digest) &&
		    std::memcmp(out.sha.data(), digest, sizeof(digest)) == 0;
		const AppInfoProvision::cache::CacheRecordFacts facts{
		    .requestedAppId = expectedAppId,
		    .metadataAppId = out.appid,
		    .declaredSize = wireSize,
		    .actualSize = out.buffer.size(),
		    .shaSize = out.sha.size(),
		    .shaMatches = shaMatches,
		    .parsed = out.buffer.find("\"appinfo\"") != std::string::npos,
		    .hasUsableContent =
		        !AppInfoText::extractDepotsAndGids(out.buffer).empty(),
		};
		if (!AppInfoProvision::cache::isCacheRecordValid(facts))
		{
			err = "metadata, SHA-1, or depot validation failed";
			return false;
		}
		return true;
	}
	catch (const std::exception& e)
	{
		err = e.what();
		return false;
	}
}

std::string appInfoLockPath(const std::string& path)
{
	return stripTrailingSlashes(path) + ".slssteam.lock";
}

std::string rollbackPath(const std::string& path)
{
	return path + ".slssteam-previous";
}

bool hasV41Magic(const std::string& path)
{
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs.is_open()) return false;
	uint8_t bytes[sizeof(uint32_t)]{};
	if (!ifs.read(reinterpret_cast<char*>(bytes), sizeof(bytes))) return false;
	return readLE<uint32_t>(bytes) == MAGIC_V41;
}

bool hasV42Magic(const std::string& path)
{
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs.is_open()) return false;
	uint8_t bytes[sizeof(uint32_t)]{};
	if (!ifs.read(reinterpret_cast<char*>(bytes), sizeof(bytes))) return false;
	return readLE<uint32_t>(bytes) == MAGIC_V42;
}

std::string recoveryPath(const std::string& path)
{
	return path + ".slssteam-corrupt." +
		std::to_string(static_cast<long long>(std::time(nullptr))) + "." +
		std::to_string(static_cast<long long>(::getpid()));
}

bool quarantineCurrent(const std::string& path)
{
	std::error_code ec;
	if (!std::filesystem::exists(path, ec)) return false;
	const auto target = recoveryPath(path);
	std::filesystem::rename(path, target, ec);
	if (ec)
	{
		g_pLog->warn("AppInfoVdf: cannot quarantine %s: %s\n",
		             path.c_str(), ec.message().c_str());
		return false;
	}
	g_pLog->warn("AppInfoVdf: quarantined invalid v41 cache %s -> %s\n",
	             path.c_str(), target.c_str());
	return true;
}

// Read the file without ever overwriting a structurally invalid cache.  If a
// previous known-good snapshot exists, restore it first; otherwise move the
// invalid v41 file aside so Steam can rebuild it instead of getting stuck in
// its "Loading user data" recovery loop.
bool readWithRecovery(const std::string& path, AppInfoFile& out,
	                  std::string& err)
{
	if (readV41(path, out, err)) return true;
	const std::string originalError = err;
	if (!hasV41Magic(path)) return false;

	const auto previousPath = rollbackPath(path);
	AppInfoFile previous;
	std::string previousError;
	if (readV41(previousPath, previous, previousError))
	{
		std::error_code ec;
		const auto corruptPath = recoveryPath(path);
		std::filesystem::rename(path, corruptPath, ec);
		if (!ec)
		{
			std::filesystem::rename(previousPath, path, ec);
			if (!ec)
			{
				out = std::move(previous);
				g_pLog->warn("AppInfoVdf: restored previous valid cache after parse failure (%s)\n",
				             originalError.c_str());
				return true;
			}
			// Do not leave the main path absent if the restore failed.
			std::error_code restoreEc;
			std::filesystem::rename(corruptPath, path, restoreEc);
		}
	}

	(void)quarantineCurrent(path);
	err = originalError;
	return false;
}

bool snapshotBeforeWrite(const std::string& path, std::string& err)
{
	std::error_code ec;
	if (!std::filesystem::exists(path, ec)) return true;
	std::filesystem::copy_file(path, rollbackPath(path),
		std::filesystem::copy_options::overwrite_existing, ec);
	if (ec)
	{
		err = "cannot create rollback snapshot: " + ec.message();
		return false;
	}
	return true;
}

bool publishChecked(const std::string& path, const AppInfoFile& file,
	               std::string& err)
{
	if (!snapshotBeforeWrite(path, err)) return false;
	if (!writeV41(path, file, err)) return false;

	AppInfoFile verify;
	std::string verifyError;
	if (readV41(path, verify, verifyError)) return true;

	// AtomicFile already guarantees that the visible file is complete.  This
	// second check catches a serializer regression before Steam sees it and
	// restores the last-good snapshot while keeping the failed output for
	// diagnosis.
	(void)quarantineCurrent(path);
	std::error_code ec;
	std::filesystem::rename(rollbackPath(path), path, ec);
	err = "post-write validation failed: " + verifyError;
	if (ec) err += "; rollback failed: " + ec.message();
	return false;
}

bool publishCheckedIfUnchanged(const std::string& path,
	                            const AtomicFile::FileIdentity& expected,
	                            const AppInfoFile& file, std::string& err)
{
	std::vector<uint8_t> serialized;
	if (!serializeV41(file, serialized))
	{
		err = "cannot serialize v41 appinfo";
		return false;
	}
	static std::atomic<unsigned long> validationSequence{0};
	const std::string validationPath = path + ".slssteam-validate." +
		std::to_string(static_cast<long long>(::getpid())) + "." +
		std::to_string(validationSequence.fetch_add(1, std::memory_order_relaxed));
	if (!AtomicFile::write(validationPath,
		reinterpret_cast<const char*>(serialized.data()), serialized.size(), err))
		return false;
	AppInfoFile validation;
	std::string validationError;
	const bool valid = readV41(validationPath, validation, validationError);
	std::error_code cleanupError;
	std::filesystem::remove(validationPath, cleanupError);
	if (!valid)
	{
		err = "pre-publish validation failed: " + validationError;
		return false;
	}
	if (cleanupError)
	{
		err = "cannot remove pre-publish validation file: " +
			cleanupError.message();
		return false;
	}

#ifdef APPINFO_VDF_TESTING
	{
		auto hook = std::move(beforeScopedPublishHook());
		beforeScopedPublishHook() = nullptr;
		if (hook) hook();
	}
#endif

	if (!AtomicFile::writeIfUnchanged(path, expected,
		reinterpret_cast<const char*>(serialized.data()), serialized.size(), err))
		return false;
	return true;
}

bool readV42WithRecovery(const std::string& shardPath, uint32_t shardIndex,
                         AppInfoFile& out, std::string& err)
{
	if (readV42(shardPath, shardIndex, out, err)) return true;
	const std::string originalError = err;
	if (!hasV42Magic(shardPath)) return false;

	const auto previousPath = rollbackPath(shardPath);
	AppInfoFile previous;
	std::string previousError;
	if (readV42(previousPath, shardIndex, previous, previousError))
	{
		std::error_code ec;
		const auto corruptPath = recoveryPath(shardPath);
		std::filesystem::rename(shardPath, corruptPath, ec);
		if (!ec)
		{
			std::filesystem::rename(previousPath, shardPath, ec);
			if (!ec)
			{
				out = std::move(previous);
				g_pLog->warn("AppInfoVdf: restored previous valid v42 shard %02x "
				             "after parse failure (%s)\n",
				             shardIndex, originalError.c_str());
				return true;
			}
			std::error_code restoreEc;
			std::filesystem::rename(corruptPath, shardPath, restoreEc);
		}
	}

	(void)quarantineCurrent(shardPath);
	err = originalError;
	return false;
}

bool readOrInitShardV42(const std::string& shardPath, uint32_t shardIndex,
                        AppInfoFile& out, bool& existed,
                        AtomicFile::FileIdentity& identity, std::string& err)
{
	std::error_code ec;
	existed = std::filesystem::exists(shardPath, ec);
	if (ec)
	{
		err = "cannot stat " + shardPath + ": " + ec.message();
		return false;
	}
	if (!existed)
	{
		out = AppInfoFile{};
		out.universe = UNIVERSE_PUBLIC;
		out.isV42 = true;
		out.shardIndex = shardIndex;
		identity = AtomicFile::FileIdentity{};
		return true;
	}
	if (!readV42WithRecovery(shardPath, shardIndex, out, err))
		return false;
	if (!AtomicFile::readIdentity(shardPath, identity))
	{
		err = "cannot identify " + shardPath;
		return false;
	}
	return true;
}

bool validateV42Serialized(const std::string& shardPath, uint32_t shardIndex,
                           const std::vector<uint8_t>& serialized,
                           std::string& err)
{
	static std::atomic<unsigned long> validationSequence{0};
	const std::string validationPath = shardPath + ".slssteam-validate." +
		std::to_string(static_cast<long long>(::getpid())) + "." +
		std::to_string(validationSequence.fetch_add(1, std::memory_order_relaxed));
	if (!AtomicFile::write(validationPath,
		reinterpret_cast<const char*>(serialized.data()), serialized.size(), err))
		return false;
	AppInfoFile validation;
	std::string validationError;
	const bool valid = readV42(validationPath, shardIndex, validation, validationError);
	std::error_code cleanupError;
	std::filesystem::remove(validationPath, cleanupError);
	if (!valid)
	{
		err = "pre-publish v42 validation failed: " + validationError;
		return false;
	}
	if (cleanupError)
	{
		err = "cannot remove pre-publish validation file: " +
			cleanupError.message();
		return false;
	}
	return true;
}

bool publishV42Checked(const std::string& shardPath, uint32_t shardIndex,
                       const AppInfoFile& file, bool existed, std::string& err)
{
	if (existed && !snapshotBeforeWrite(shardPath, err)) return false;
	if (!writeV42(shardPath, file, err)) return false;

	AppInfoFile verify;
	std::string verifyError;
	if (readV42(shardPath, shardIndex, verify, verifyError)) return true;

	(void)quarantineCurrent(shardPath);
	if (existed)
	{
		std::error_code ec;
		std::filesystem::rename(rollbackPath(shardPath), shardPath, ec);
		err = "post-write v42 validation failed: " + verifyError;
		if (ec) err += "; rollback failed: " + ec.message();
	}
	else
	{
		err = "post-write v42 validation failed: " + verifyError;
	}
	return false;
}

struct PreparedV42Shard
{
	uint32_t shardIndex = 0;
	std::string path;
	bool existed = false;
	AtomicFile::FileIdentity identity{};
	std::vector<uint8_t> serialized;
};

bool publishV42PreparedBatch(const std::vector<PreparedV42Shard>& shards,
                             bool createRollback, std::string& err)
{
	if (shards.empty()) return true;
	AtomicFile::DeferSync deferSync;
	for (const auto& s : shards)
	{
		if (createRollback && s.existed && !snapshotBeforeWrite(s.path, err))
			return false;

#ifdef APPINFO_VDF_TESTING
		{
			auto hook = std::move(beforeScopedPublishHook());
			beforeScopedPublishHook() = nullptr;
			if (hook) hook();
		}
#endif

		if (s.existed)
		{
			if (!AtomicFile::writeIfUnchanged(
				s.path, s.identity,
				reinterpret_cast<const char*>(s.serialized.data()),
				s.serialized.size(), err))
				return false;
		}
		else
		{
			if (!AtomicFile::writeIfAbsent(
				s.path,
				reinterpret_cast<const char*>(s.serialized.data()),
				s.serialized.size(), err))
				return false;
		}
	}
	return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::string findExistingPath()
{
	const char* home = std::getenv("HOME");
	if (!home) return {};
	static const char* roots[] = {
		"/.steam/steam",
		"/.steam/debian-installation",
		"/.local/share/Steam",
	};
	for (const char* root : roots)
	{
		const std::string base = std::string(home) + root + "/appcache/";
		// The PICS callbacks call this on Steam's CM thread; a path that
		// cannot be resolved (a symlink loop, no permission) is skipped.
		// Match Steam's own precedence in CAppInfoCache::ThreadedReadFromDisk:
		// legacy monolithic appinfo.vdf first (if present for migration),
		// otherwise the sharded v42 appcache/appinfo/ directory.
		std::error_code ec;
		const std::string legacy = base + "appinfo.vdf";
		if (std::filesystem::is_regular_file(legacy, ec) && !ec)
			return legacy;
		ec.clear();
		const std::string sharded = base + "appinfo";
		if (std::filesystem::is_directory(sharded, ec) && !ec)
			return sharded;
	}
	return {};
}

bool injectApp(const std::string& path,
               uint32_t appid,
               uint32_t changeNumber,
               const std::string& sha,
               const std::string& wireBuffer)
{
	ProcessLock::FileLock lock(appInfoLockPath(path));
	if (lock.heldByAnother())
	{
		g_pLog->info("AppInfoVdf: another writer owns %s; skipping app=%u\n",
		              appInfoLockPath(path).c_str(), appid);
		return false;
	}

	if (isShardedDir(path))
	{
		const uint32_t shard = shardIndexForApp(appid);
		const std::string sPath = shardFilePath(path, shard);
		std::string err;
		AppInfoFile file;
		bool existed = false;
		AtomicFile::FileIdentity identity{};
		if (!readOrInitShardV42(sPath, shard, file, existed, identity, err))
		{
			g_pLog->warn("AppInfoVdf: cannot read %s for app=%u: %s\n",
			             sPath.c_str(), appid, err.c_str());
			return false;
		}
		bool changed = false;
		if (!mergeAppImpl(file, appid, changeNumber, sha, wireBuffer,
		                  changed, err))
		{
			g_pLog->warn("AppInfoVdf: injectApp(%u) failed: %s\n",
			             appid, err.c_str());
			return false;
		}
		if (changed && !publishV42Checked(sPath, shard, file, existed, err))
		{
			g_pLog->warn("AppInfoVdf: publish app=%u failed: %s\n",
			             appid, err.c_str());
			return false;
		}
		g_pLog->info("AppInfoVdf: injected app=%u change=%u into %s\n",
		             appid, changeNumber, sPath.c_str());
		return true;
	}

	std::string err;
	AppInfoFile file;
	if (!readWithRecovery(path, file, err))
	{
		g_pLog->warn("AppInfoVdf: cannot read %s for app=%u: %s\n",
		             path.c_str(), appid, err.c_str());
		return false;
	}

	bool changed = false;
	if (!mergeAppImpl(file, appid, changeNumber, sha, wireBuffer,
	                  changed, err))
	{
		g_pLog->warn("AppInfoVdf: injectApp(%u) failed: %s\n",
		              appid, err.c_str());
		return false;
	}
	if (changed && !publishChecked(path, file, err))
	{
		g_pLog->warn("AppInfoVdf: publish app=%u failed: %s\n",
		             appid, err.c_str());
		return false;
	}
	g_pLog->info("AppInfoVdf: injected app=%u change=%u into %s\n",
	             appid, changeNumber, path.c_str());
	return true;
}

namespace
{
// Entries Steam holds from our splices, and those a runtime splice wrote but
// Steam has not reloaded yet. Steam's CM thread reads them, so readers only
// try the lock, while g_splicedApps serves the outgoing filter lock-free.
std::mutex g_heldEntriesMu;
std::unordered_map<uint32_t, HeldEntry> g_heldEntries;
std::unordered_map<uint32_t, HeldEntry> g_stagedEntries;
HotReloadState::Store g_splicedApps;

void publishSplicedAppsLocked()
{
	std::unordered_set<uint32_t> ids;
	ids.reserve(g_heldEntries.size() + g_stagedEntries.size());
	for (const auto& [appId, _] : g_heldEntries) ids.insert(appId);
	for (const auto& [appId, _] : g_stagedEntries) ids.insert(appId);
	(void)g_splicedApps.publish(ids);
}

void recordEntries(std::unordered_map<uint32_t, HeldEntry>& into,
                   std::vector<std::pair<uint32_t, HeldEntry>> entries)
{
	std::lock_guard<std::mutex> lock(g_heldEntriesMu);
	for (auto& [appId, entry] : entries) into[appId] = std::move(entry);
	publishSplicedAppsLocked();
}

bool wireHasDepots(const std::string& wire) noexcept
{
	try
	{
		const YAML::Node body = KvText::parseAppinfo(wire);
		if (!body || !body.IsMap()) return false;
		const YAML::Node depots = body["depots"];
		return depots && depots.IsMap() && depots.size() > 0;
	}
	catch (...)
	{
		return false;
	}
}

bool skipBinaryKvValue(const std::vector<uint8_t>& data, size_t& pos,
                       uint8_t type, unsigned int depth) noexcept
{
	if (depth > 128) return false;
	switch (type)
	{
	case KV::ChildObject:
		while (pos < data.size())
		{
			const uint8_t childType = data[pos++];
			if (childType == KV::End || childType == KV::AlternateEnd)
				return true;
			if (data.size() - pos < sizeof(uint32_t)) return false;
			pos += sizeof(uint32_t);
			if (!skipBinaryKvValue(data, pos, childType, depth + 1))
				return false;
		}
		return false;
	case KV::String:
	{
		const auto* begin = data.data() + pos;
		const auto* nul = static_cast<const uint8_t*>(
			std::memchr(begin, 0, data.size() - pos));
		if (!nul) return false;
		pos += static_cast<size_t>(nul - begin) + 1;
		return true;
	}
	case KV::Int32:
	case KV::Float32:
	case KV::Pointer:
	case KV::Color:
		if (data.size() - pos < 4) return false;
		pos += 4;
		return true;
	case KV::UInt64:
	case KV::Int64:
		if (data.size() - pos < 8) return false;
		pos += 8;
		return true;
	case KV::WideString:
		while (data.size() - pos >= 2)
		{
			const uint16_t ch = readLE<uint16_t>(data.data() + pos);
			pos += 2;
			if (ch == 0) return true;
		}
		return false;
	default:
		return false;
	}
}

// True iff an existing v41 binary KV blob already carries a non-empty `depots`
// block under `appinfo`.  Fails closed (returns true) on any malformed or
// unrecognized binary KV so we never overwrite a Steam-supplied entry we
// cannot confidently classify as metadata-only.
bool binaryVdfHasDepots(const std::vector<uint8_t>& data,
                        const AppInfoFile& file) noexcept
{
	if (data.empty()) return true;
	size_t pos = 0;
	while (pos < data.size())
	{
		const uint8_t rootType = data[pos++];
		if (rootType == KV::End || rootType == KV::AlternateEnd) return false;
		if (data.size() - pos < sizeof(uint32_t)) return true;
		const uint32_t rootKeyIdx = readLE<uint32_t>(data.data() + pos);
		pos += sizeof(uint32_t);
		if (rootKeyIdx >= file.strings.size()) return true;
		if (rootType == KV::ChildObject &&
		    equalsIgnoreCaseAscii(file.strings[rootKeyIdx], "appinfo"))
		{
			while (pos < data.size())
			{
				const uint8_t type = data[pos++];
				if (type == KV::End || type == KV::AlternateEnd) return false;
				if (data.size() - pos < sizeof(uint32_t)) return true;
				const uint32_t keyIdx = readLE<uint32_t>(data.data() + pos);
				pos += sizeof(uint32_t);
				if (keyIdx >= file.strings.size()) return true;
				if (type == KV::ChildObject &&
				    equalsIgnoreCaseAscii(file.strings[keyIdx], "depots"))
				{
					if (pos < data.size() && data[pos] != KV::End &&
					    data[pos] != KV::AlternateEnd)
						return true;
				}
				if (!skipBinaryKvValue(data, pos, type, 2)) return true;
			}
			return true;
		}
		if (!skipBinaryKvValue(data, pos, rootType, 1)) return true;
	}
	return true;
}

void addLowerToolName(std::unordered_set<std::string>& outLower,
                      std::string_view token)
{
	while (!token.empty() &&
	       (token.front() == ' ' || token.front() == '\t' ||
	        token.front() == '\r' || token.front() == '\n'))
		token.remove_prefix(1);
	while (!token.empty() &&
	       (token.back() == ' ' || token.back() == '\t' ||
	        token.back() == '\r' || token.back() == '\n'))
		token.remove_suffix(1);
	if (token.empty()) return;
	std::string lowered;
	lowered.reserve(token.size());
	for (char c : token)
		lowered.push_back(static_cast<char>(
			Ascii::toLower(static_cast<unsigned char>(c))));
	outLower.insert(std::move(lowered));
}

void addLowerToolAliases(std::unordered_set<std::string>& outLower,
                         std::string_view csv)
{
	size_t i = 0;
	while (i < csv.size())
	{
		size_t j = csv.find(',', i);
		if (j == std::string_view::npos) j = csv.size();
		addLowerToolName(outLower, csv.substr(i, j - i));
		i = j + 1;
	}
}

bool extractCompatToolsFromBinaryVdf(
	const std::vector<uint8_t>& data,
	const AppInfoFile& file,
	std::unordered_set<std::string>& outLower) noexcept
{
	if (data.empty()) return false;
	size_t pos = 0;
	while (pos < data.size())
	{
		const uint8_t rootType = data[pos++];
		if (rootType == KV::End || rootType == KV::AlternateEnd) return false;
		if (data.size() - pos < sizeof(uint32_t)) return false;
		const uint32_t rootKeyIdx = readLE<uint32_t>(data.data() + pos);
		pos += sizeof(uint32_t);
		if (rootKeyIdx >= file.strings.size()) return false;
		if (rootType != KV::ChildObject ||
		    !equalsIgnoreCaseAscii(file.strings[rootKeyIdx], "appinfo"))
		{
			if (!skipBinaryKvValue(data, pos, rootType, 1)) return false;
			continue;
		}
		while (pos < data.size())
		{
			const uint8_t secType = data[pos++];
			if (secType == KV::End || secType == KV::AlternateEnd) return false;
			if (data.size() - pos < sizeof(uint32_t)) return false;
			const uint32_t secKeyIdx = readLE<uint32_t>(data.data() + pos);
			pos += sizeof(uint32_t);
			if (secKeyIdx >= file.strings.size()) return false;
			if (secType != KV::ChildObject ||
			    !equalsIgnoreCaseAscii(file.strings[secKeyIdx], "extended"))
			{
				if (!skipBinaryKvValue(data, pos, secType, 2)) return false;
				continue;
			}
			while (pos < data.size())
			{
				const uint8_t extType = data[pos++];
				if (extType == KV::End || extType == KV::AlternateEnd) return false;
				if (data.size() - pos < sizeof(uint32_t)) return false;
				const uint32_t extKeyIdx = readLE<uint32_t>(data.data() + pos);
				pos += sizeof(uint32_t);
				if (extKeyIdx >= file.strings.size()) return false;
				if (extType != KV::ChildObject ||
				    !equalsIgnoreCaseAscii(file.strings[extKeyIdx], "compat_tools"))
				{
					if (!skipBinaryKvValue(data, pos, extType, 3)) return false;
					continue;
				}
				const size_t before = outLower.size();
				while (pos < data.size())
				{
					const uint8_t toolType = data[pos++];
					if (toolType == KV::End || toolType == KV::AlternateEnd)
						return outLower.size() > before;
					if (data.size() - pos < sizeof(uint32_t)) return false;
					const uint32_t toolKeyIdx = readLE<uint32_t>(data.data() + pos);
					pos += sizeof(uint32_t);
					if (toolKeyIdx >= file.strings.size()) return false;
					if (toolType != KV::ChildObject)
					{
						if (!skipBinaryKvValue(data, pos, toolType, 4)) return false;
						continue;
					}
					addLowerToolName(outLower, file.strings[toolKeyIdx]);
					while (pos < data.size())
					{
						const uint8_t propType = data[pos++];
						if (propType == KV::End || propType == KV::AlternateEnd)
							break;
						if (data.size() - pos < sizeof(uint32_t)) return false;
						const uint32_t propKeyIdx = readLE<uint32_t>(data.data() + pos);
						pos += sizeof(uint32_t);
						if (propKeyIdx >= file.strings.size()) return false;
						if (propType == KV::String &&
						    equalsIgnoreCaseAscii(file.strings[propKeyIdx], "aliases"))
						{
							const auto* begin = data.data() + pos;
							const auto* nul = static_cast<const uint8_t*>(
								std::memchr(begin, 0, data.size() - pos));
							if (!nul) return false;
							addLowerToolAliases(
								outLower,
								std::string_view(
									reinterpret_cast<const char*>(begin),
									static_cast<size_t>(nul - begin)));
							pos += static_cast<size_t>(nul - begin) + 1;
							continue;
						}
						if (!skipBinaryKvValue(data, pos, propType, 5)) return false;
					}
				}
				return outLower.size() > before;
			}
			return false;
		}
		return false;
	}
	return false;
}
} // namespace

std::optional<HeldEntry> heldEntry(uint32_t appId) noexcept
{
	try
	{
		std::unique_lock<std::mutex> lock(g_heldEntriesMu, std::try_to_lock);
		if (!lock.owns_lock()) return std::nullopt;
		const auto found = g_heldEntries.find(appId);
		if (found != g_heldEntries.end()) return found->second;
		const auto staged = g_stagedEntries.find(appId);
		if (staged != g_stagedEntries.end()) return staged->second;
		return std::nullopt;
	}
	catch (...)
	{
		return std::nullopt;
	}
}

bool hasSplicedEntry(uint32_t appId) noexcept
{
	try
	{
		return g_splicedApps.readHandle().contains(appId);
	}
	catch (...)
	{
		return false;
	}
}

void commitLiveEntries(const std::vector<uint32_t>& appIds) noexcept
{
	try
	{
		std::lock_guard<std::mutex> lock(g_heldEntriesMu);
		for (const uint32_t appId : appIds)
		{
			const auto staged = g_stagedEntries.find(appId);
			if (staged == g_stagedEntries.end()) continue;
			g_heldEntries[appId] = std::move(staged->second);
			g_stagedEntries.erase(staged);
		}
		publishSplicedAppsLocked();
	}
	catch (...)
	{
	}
}

void dropStagedEntries(const std::vector<uint32_t>& appIds) noexcept
{
	try
	{
		std::lock_guard<std::mutex> lock(g_heldEntriesMu);
		for (const uint32_t appId : appIds) g_stagedEntries.erase(appId);
		publishSplicedAppsLocked();
	}
	catch (...)
	{
	}
}

int injectAllCached(const std::string& path)
{
	const auto cacheDir = g_config.getDir() + "/cache";
	std::error_code cacheDirError;
	if (!std::filesystem::exists(cacheDir, cacheDirError)) return 0;

	// Wait for any competing login splice so this process merges after it and
	// records every entry Steam will read; an unusable lock proceeds cleanly.
	ProcessLock::FileLock lock(appInfoLockPath(path), false);
	if (lock.heldByAnother())
	{
		g_pLog->info("AppInfoVdf: another writer owns %s; skipping cache splice\n",
		              appInfoLockPath(path).c_str());
		return 0;
	}

	ProcessLock::FileLock cacheLock(AppInfoProvision::cacheLockPath(), false);
	if (cacheLock.heldByAnother())
	{
		g_pLog->info("AppInfoVdf: unable to lock provision cache; skipping cache splice\n");
		return 0;
	}

	const auto managed = g_config.managedAppIds.get();
	const auto active = g_config.addedAppIds.get();
	const std::string quarantineSuffix =
		".orphaned." +
		std::to_string(static_cast<long long>(std::time(nullptr))) + "." +
		std::to_string(static_cast<long long>(::getpid()));
	for (const auto& record : SynthMark::quarantineOrphans(
		cacheDir, active, quarantineSuffix))
	{
		g_pLog->infoOnce("AppInfoVdf: quarantined orphan app cache %s -> %s\n",
		                record.original.string().c_str(),
		                record.quarantined.string().c_str());
	}

	struct CachedMetadata
	{
		std::filesystem::path path;
		uint32_t appId = 0;
	};
	std::vector<CachedMetadata> metadata;
	std::error_code iterError;
	for (std::filesystem::directory_iterator it(cacheDir, iterError), end;
	     it != end && !iterError; it.increment(iterError))
	{
		// An entry that cannot be stat-ed (a symlink loop) is skipped.
		std::error_code typeError;
		if (!it->is_regular_file(typeError) || typeError) continue;
		const auto fname = it->path().filename().string();
		uint32_t expectedAppId = 0;
		if (parsePicsBufferName(fname, expectedAppId))
			metadata.push_back({it->path(), expectedAppId});
	}
	std::sort(metadata.begin(), metadata.end(),
	          [](const CachedMetadata& a, const CachedMetadata& b) {
			  return a.path < b.path;
	          });

	if (isShardedDir(path))
	{
		std::map<uint32_t, std::vector<CachedBuffer>> byShard;
		for (const auto& record : metadata)
		{
			const auto& metaPath = record.path;
			const auto fname = metaPath.filename().string();
			const uint32_t expectedAppId = record.appId;

			CachedBuffer cb;
			std::string err;
			if (managed.count(expectedAppId) == 0)
			{
				g_pLog->infoOnce("AppInfoVdf: skipping orphan cache app=%u (%s)\n",
				                expectedAppId, fname.c_str());
				continue;
			}
			if (!loadCachedBuffer(metaPath.string(), expectedAppId, cb, err))
			{
				g_pLog->debug("AppInfoVdf: skip %s: %s\n",
				              fname.c_str(), err.c_str());
				continue;
			}
			byShard[shardIndexForApp(cb.appid)].push_back(std::move(cb));
		}

		std::vector<PreparedV42Shard> prepared;
		std::vector<std::pair<uint32_t, HeldEntry>> spliced;
		int injected = 0;
		for (const auto& [shard, buffers] : byShard)
		{
			const std::string sPath = shardFilePath(path, shard);
			AppInfoFile file;
			bool existed = false;
			AtomicFile::FileIdentity identity{};
			std::string readError;
			if (!readOrInitShardV42(sPath, shard, file, existed, identity, readError))
			{
				g_pLog->warn("AppInfoVdf: refusing to modify %s: %s\n",
				             sPath.c_str(), readError.c_str());
				continue;
			}

			bool shardChanged = false;
			for (const auto& cb : buffers)
			{
				bool entryChanged = false;
				std::string err;
				if (mergeAppImpl(file, cb.appid, cb.change_number, cb.sha, cb.buffer,
				                 entryChanged, err))
				{
					++injected;
					shardChanged = shardChanged || entryChanged;
					spliced.push_back({cb.appid, {cb.change_number, cb.sha, cb.buffer.size()}});
				}
				else
				{
					g_pLog->debug("AppInfoVdf: skip app=%u during v42 merge: %s\n",
					              cb.appid, err.c_str());
				}
			}

			if (shardChanged)
			{
				PreparedV42Shard ps;
				ps.shardIndex = shard;
				ps.path = sPath;
				ps.existed = existed;
				ps.identity = identity;
				std::string serErr;
				if (!serializeV42(file, ps.serialized) ||
				    !validateV42Serialized(sPath, shard, ps.serialized, serErr))
				{
					g_pLog->warn("AppInfoVdf: v42 shard %02x validation failed: %s\n",
					             shard, serErr.empty() ? "serialization failed" : serErr.c_str());
					return 0;
				}
				prepared.push_back(std::move(ps));
			}
		}

		std::string writeError;
		if (!publishV42PreparedBatch(prepared, /*createRollback=*/true, writeError))
		{
			g_pLog->warn("AppInfoVdf: v42 transaction aborted after %d entries: %s\n",
			             injected, writeError.c_str());
			return 0;
		}
		recordEntries(g_heldEntries, std::move(spliced));
		if (injected > 0)
		{
			g_pLog->debug("AppInfoVdf: injectAllCached (v42) -> %d entries across %zu shard(s)\n",
			              injected, byShard.size());
		}
		return injected;
	}

	AppInfoFile file;
	std::string readError;
	if (!readWithRecovery(path, file, readError))
	{
		g_pLog->warn("AppInfoVdf: refusing to modify %s: %s\n",
		             path.c_str(), readError.c_str());
		return 0;
	}
	AtomicFile::FileIdentity inputIdentity{};
	if (!AtomicFile::readIdentity(path, inputIdentity))
	{
		g_pLog->warn("AppInfoVdf: cannot identify %s for the cache splice\n",
		             path.c_str());
		return 0;
	}

	std::vector<std::pair<uint32_t, HeldEntry>> spliced;
	int injected = 0;
	bool changed = false;
	for (const auto& record : metadata)
	{
		const auto& metaPath = record.path;
		const auto fname = metaPath.filename().string();
		const uint32_t expectedAppId = record.appId;

		CachedBuffer cb;
		std::string err;
		if (managed.count(expectedAppId) == 0)
		{
			g_pLog->infoOnce("AppInfoVdf: skipping orphan cache app=%u (%s)\n",
			                expectedAppId, fname.c_str());
			continue;
		}
		if (!loadCachedBuffer(metaPath.string(), expectedAppId, cb, err))
		{
			g_pLog->debug("AppInfoVdf: skip %s: %s\n",
			              fname.c_str(), err.c_str());
			continue;
		}
		bool entryChanged = false;
		if (mergeAppImpl(file, cb.appid, cb.change_number, cb.sha, cb.buffer,
		                 entryChanged, err))
		{
			++injected;
			changed = changed || entryChanged;
			spliced.push_back({cb.appid, {cb.change_number, cb.sha, cb.buffer.size()}});
		}
		else
		{
			g_pLog->debug("AppInfoVdf: skip %s during merge: %s\n",
			              fname.c_str(), err.c_str());
		}
	}
	if (changed)
	{
		// Keep the rollback snapshot readWithRecovery() restores from, then
		// publish conditionally. The unconditional write this replaced was the
		// reason the lock had to be treated as mandatory here.
		std::string writeError;
		if (!snapshotBeforeWrite(path, writeError) ||
			!publishCheckedIfUnchanged(path, inputIdentity, file, writeError))
		{
			g_pLog->warn("AppInfoVdf: transaction aborted after %d entries: %s\n",
			             injected, writeError.c_str());
			return 0;
		}
	}
	// The boot splice runs before Steam reads the file.
	recordEntries(g_heldEntries, std::move(spliced));
	if (injected > 0)
	{
		g_pLog->debug("AppInfoVdf: injectAllCached -> %d entries\n", injected);
	}
	return injected;
}

int injectCachedApps(const std::string& path,
	                 const std::unordered_set<uint32_t>& requestedApps)
{
	if (requestedApps.empty()) return 0;

	// Skip only for real contention. An unusable lock path used to abort the
	// whole live splice silently, which left the hot-added app without an
	// appinfo entry until the next Steam restart. The write below is a
	// compare-and-swap on the file identity, so proceeding without a trusted
	// lock cannot corrupt the file: a competing writer changes the identity and
	// the publish aborts cleanly instead.
	ProcessLock::FileLock lock(appInfoLockPath(path));
	if (lock.heldByAnother())
	{
		g_pLog->info("AppInfoVdf: another writer owns %s; skipping live splice\n",
		             appInfoLockPath(path).c_str());
		return 0;
	}
	ProcessLock::FileLock cacheLock(AppInfoProvision::cacheLockPath(), false);
	if (cacheLock.heldByAnother())
	{
		g_pLog->info("AppInfoVdf: provision cache is busy; skipping live splice\n");
		return 0;
	}

	if (isShardedDir(path))
	{
		const auto managed = g_config.managedAppIds.get();
		const auto cacheDir = g_config.getDir() + "/cache";
		std::map<uint32_t, std::vector<CachedBuffer>> byShard;
		for (const uint32_t appId : requestedApps)
		{
			if (appId == 0 || managed.count(appId) == 0) continue;
			const std::string metaPath = cacheDir + "/picsbuffer_" +
				std::to_string(appId) + ".yaml";
			CachedBuffer cb;
			std::string err;
			if (!loadCachedBuffer(metaPath, appId, cb, err))
			{
				g_pLog->warn("AppInfoVdf: live splice rejected cache pair for "
				             "app=%u: %s\n", appId, err.c_str());
				continue;
			}
			byShard[shardIndexForApp(cb.appid)].push_back(std::move(cb));
		}

		std::vector<PreparedV42Shard> prepared;
		std::vector<std::pair<uint32_t, HeldEntry>> spliced;
		int injected = 0;
		for (const auto& [shard, buffers] : byShard)
		{
			const std::string sPath = shardFilePath(path, shard);
			AppInfoFile file;
			bool existed = false;
			AtomicFile::FileIdentity identity{};
			std::string readError;
			if (!readOrInitShardV42(sPath, shard, file, existed, identity, readError))
			{
				g_pLog->warn("AppInfoVdf: cannot read %s for the live splice: %s\n",
				             sPath.c_str(), readError.c_str());
				return 0;
			}

			bool shardChanged = false;
			for (const auto& cb : buffers)
			{
				bool entryChanged = false;
				std::string err;
				if (!mergeAppImpl(file, cb.appid, cb.change_number, cb.sha, cb.buffer,
				                  entryChanged, err))
				{
					g_pLog->warn("AppInfoVdf: live splice could not merge app=%u: %s\n",
					             cb.appid, err.c_str());
					continue;
				}
				++injected;
				shardChanged = shardChanged || entryChanged;
				spliced.push_back({cb.appid, {cb.change_number, cb.sha, cb.buffer.size()}});
			}

			if (shardChanged)
			{
				PreparedV42Shard ps;
				ps.shardIndex = shard;
				ps.path = sPath;
				ps.existed = existed;
				ps.identity = identity;
				std::string serErr;
				if (!serializeV42(file, ps.serialized) ||
				    !validateV42Serialized(sPath, shard, ps.serialized, serErr))
				{
					g_pLog->warn("AppInfoVdf: scoped v42 validation failed for shard %02x: %s\n",
					             shard, serErr.empty() ? "serialization failed" : serErr.c_str());
					return 0;
				}
				prepared.push_back(std::move(ps));
			}
		}

		std::string writeError;
		if (!publishV42PreparedBatch(prepared, /*createRollback=*/false, writeError))
		{
			g_pLog->warn("AppInfoVdf: scoped v42 transaction aborted: %s\n",
			             writeError.c_str());
			return 0;
		}
		recordEntries(g_stagedEntries, std::move(spliced));
		return injected;
	}

	AppInfoFile file;
	std::string readError;
	if (!readWithRecovery(path, file, readError))
	{
		g_pLog->warn("AppInfoVdf: cannot read %s for the live splice: %s\n",
		             path.c_str(), readError.c_str());
		return 0;
	}
	AtomicFile::FileIdentity inputIdentity{};
	if (!AtomicFile::readIdentity(path, inputIdentity))
	{
		g_pLog->warn("AppInfoVdf: cannot identify %s for the live splice\n",
		             path.c_str());
		return 0;
	}

	const auto managed = g_config.managedAppIds.get();
	const auto cacheDir = g_config.getDir() + "/cache";
	std::vector<std::pair<uint32_t, HeldEntry>> spliced;
	int injected = 0;
	bool changed = false;
	for (const uint32_t appId : requestedApps)
	{
		if (appId == 0 || managed.count(appId) == 0) continue;
		const std::string metaPath = cacheDir + "/picsbuffer_" +
			std::to_string(appId) + ".yaml";
		CachedBuffer cb;
		std::string err;
		if (!loadCachedBuffer(metaPath, appId, cb, err))
		{
			g_pLog->warn("AppInfoVdf: live splice rejected cache pair for "
			             "app=%u: %s\n", appId, err.c_str());
			continue;
		}
		bool entryChanged = false;
		if (!mergeAppImpl(file, cb.appid, cb.change_number, cb.sha, cb.buffer,
		                  entryChanged, err))
		{
			g_pLog->warn("AppInfoVdf: live splice could not merge app=%u: %s\n",
			             appId, err.c_str());
			continue;
		}
		++injected;
		changed = changed || entryChanged;
		spliced.push_back({cb.appid, {cb.change_number, cb.sha, cb.buffer.size()}});
	}
	if (changed)
	{
		std::string writeError;
		if (!publishCheckedIfUnchanged(path, inputIdentity, file, writeError))
		{
			g_pLog->warn("AppInfoVdf: scoped transaction aborted: %s\n",
			             writeError.c_str());
			return 0;
		}
	}
	// Steam holds these only after it reloads the file (commitLiveEntries).
	recordEntries(g_stagedEntries, std::move(spliced));
	return injected;
}

int injectValidatedMetadataApps(
	const std::string& path,
	const std::vector<MetadataApp>& metadataApps)

{
	return injectValidatedMetadataAppsGuarded(
		path, metadataApps, nullptr, nullptr);
}

int injectValidatedMetadataAppsGuarded(
	const std::string& path,
	const std::vector<MetadataApp>& metadataApps,
	void* context,
	MetadataCommitGuard guard)
{
	if (metadataApps.empty()) return 0;

	// Contention is the only reason to stand down; the publish below is a
	// compare-and-swap on the file identity, so an untrustworthy lock path does
	// not have to cost us the transaction.
	ProcessLock::FileLock lock(appInfoLockPath(path));
	if (lock.heldByAnother())
	{
		g_pLog->info("AppInfoVdf: another writer owns %s; skipping DLC metadata "
		             "splice\n", appInfoLockPath(path).c_str());
		return 0;
	}
	if (guard != nullptr && !guard(context)) return 0;

	if (isShardedDir(path))
	{
		std::map<uint32_t, std::vector<const MetadataApp*>> byShard;
		for (const MetadataApp& app : metadataApps)
		{
			if (app.appid == 0)
			{
				g_pLog->warn("AppInfoVdf: DLC metadata record has no appid; skipped\n");
				continue;
			}
			byShard[shardIndexForApp(app.appid)].push_back(&app);
		}

		std::vector<PreparedV42Shard> prepared;
		std::vector<std::pair<uint32_t, HeldEntry>> splicedDepotEntries;
		int accounted = 0;
		for (const auto& [shard, apps] : byShard)
		{
			const std::string sPath = shardFilePath(path, shard);
			AppInfoFile file;
			bool existed = false;
			AtomicFile::FileIdentity identity{};
			std::string error;
			if (!readOrInitShardV42(sPath, shard, file, existed, identity, error))
				return 0;

			bool shardChanged = false;
			for (const MetadataApp* appPtr : apps)
			{
				const MetadataApp& app = *appPtr;
				const bool incomingHasDepots = wireHasDepots(app.wireBuffer);
				const auto existingIt = std::find_if(
					file.apps.begin(), file.apps.end(),
					[&app](const AppEntry& entry) { return entry.appid == app.appid; });
				if (existingIt != file.apps.end())
				{
					if (incomingHasDepots &&
					    existingIt->change_number == app.changeNumber &&
					    app.sha.size() == 20 &&
					    std::memcmp(existingIt->sha, app.sha.data(), 20) == 0)
					{
						splicedDepotEntries.push_back(
							{app.appid, {app.changeNumber, app.sha, app.wireBuffer.size()}});
						++accounted;
						continue;
					}
					if (!incomingHasDepots ||
					    binaryVdfHasDepots(existingIt->binary_vdf, file))
					{
						++accounted;
						continue;
					}
				}
				bool entryChanged = false;
				if (!mergeAppImpl(file, app.appid, app.changeNumber, app.sha,
				                  app.wireBuffer, entryChanged, error))
				{
					g_pLog->warn("AppInfoVdf: DLC metadata merge failed for app=%u: %s\n",
					             app.appid, error.c_str());
					continue;
				}
				++accounted;
				shardChanged = shardChanged || entryChanged;
				if (incomingHasDepots)
				{
					splicedDepotEntries.push_back(
						{app.appid, {app.changeNumber, app.sha, app.wireBuffer.size()}});
				}
			}

			if (shardChanged)
			{
				PreparedV42Shard ps;
				ps.shardIndex = shard;
				ps.path = sPath;
				ps.existed = existed;
				ps.identity = identity;
				std::string serErr;
				if (!serializeV42(file, ps.serialized) ||
				    !validateV42Serialized(sPath, shard, ps.serialized, serErr))
				{
					g_pLog->warn("AppInfoVdf: DLC metadata v42 validation failed for shard %02x: %s\n",
					             shard, serErr.empty() ? "serialization failed" : serErr.c_str());
					return 0;
				}
				prepared.push_back(std::move(ps));
			}
		}

		std::string error;
		if (!publishV42PreparedBatch(prepared, /*createRollback=*/false, error))
		{
			g_pLog->warn("AppInfoVdf: DLC metadata v42 transaction aborted: %s\n",
			             error.c_str());
			return 0;
		}
		if (!splicedDepotEntries.empty())
		{
			recordEntries(guard == nullptr ? g_heldEntries : g_stagedEntries,
			              std::move(splicedDepotEntries));
		}
		return accounted;
	}

	AppInfoFile file;
	std::string error;
	if (!readWithRecovery(path, file, error)) return 0;
	AtomicFile::FileIdentity inputIdentity{};
	if (!AtomicFile::readIdentity(path, inputIdentity)) return 0;

	// One bad record must not cost every other app its DLC. Aborting the batch
	// here discarded the whole splice for every managed base, and did it without
	// a log line. Account for the entries that are now present instead, and let
	// the caller compare that against what it asked for.
	std::vector<std::pair<uint32_t, HeldEntry>> splicedDepotEntries;
	bool changed = false;
	int accounted = 0;
	for (const MetadataApp& app : metadataApps)
	{
		if (app.appid == 0)
		{
			g_pLog->warn("AppInfoVdf: DLC metadata record has no appid; skipped\n");
			continue;
		}
		const bool incomingHasDepots = wireHasDepots(app.wireBuffer);
		const auto existingIt = std::find_if(
			file.apps.begin(), file.apps.end(),
			[&app](const AppEntry& entry) { return entry.appid == app.appid; });
		if (existingIt != file.apps.end())
		{
			if (incomingHasDepots &&
			    existingIt->change_number == app.changeNumber &&
			    app.sha.size() == 20 &&
			    std::memcmp(existingIt->sha, app.sha.data(), 20) == 0)
			{
				// Already our exact depot-bearing DLC entry (e.g. second boot):
				// record it so outgoing PICS filtering still protects it.
				splicedDepotEntries.push_back(
					{app.appid, {app.changeNumber, app.sha, app.wireBuffer.size()}});
				++accounted;
				continue;
			}
			// Keep insert-only protection against downgrading Steam-supplied
			// entries, EXCEPT when the incoming DLC carries keyed depots and
			// the existing entry has no depots (metadata-only).
			if (!incomingHasDepots ||
			    binaryVdfHasDepots(existingIt->binary_vdf, file))
			{
				++accounted;
				continue;
			}
		}
		bool entryChanged = false;
		if (!mergeAppImpl(file, app.appid, app.changeNumber, app.sha,
		                  app.wireBuffer, entryChanged, error))
		{
			g_pLog->warn("AppInfoVdf: DLC metadata merge failed for app=%u: %s\n",
			             app.appid, error.c_str());
			continue;
		}
		++accounted;
		changed = changed || entryChanged;
		if (incomingHasDepots)
		{
			splicedDepotEntries.push_back(
				{app.appid, {app.changeNumber, app.sha, app.wireBuffer.size()}});
		}
	}
	if (changed && !publishCheckedIfUnchanged(
		path, inputIdentity, file, error))
	{
		g_pLog->warn("AppInfoVdf: DLC metadata transaction aborted: %s\n",
		             error.c_str());
		return 0;
	}
	if (!splicedDepotEntries.empty())
	{
		recordEntries(guard == nullptr ? g_heldEntries : g_stagedEntries,
		              std::move(splicedDepotEntries));
	}
	return accounted;
}

bool extractCompatToolNames(
	const std::string& path,
	std::unordered_set<std::string>& outLower) noexcept
{
	if (path.empty()) return false;
	try
	{
		constexpr uint32_t kSteamPlayManifestsAppId = 891390u;
		AppInfoFile file;
		std::string err;
		if (isShardedDir(path))
		{
			const uint32_t shard = shardIndexForApp(kSteamPlayManifestsAppId);
			if (!readV42(shardFilePath(path, shard), shard, file, err))
				return false;
		}
		else
		{
			if (!readV41(path, file, err))
				return false;
		}
		for (const AppEntry& entry : file.apps)
		{
			if (entry.appid == kSteamPlayManifestsAppId)
				return extractCompatToolsFromBinaryVdf(
					entry.binary_vdf, file, outLower);
		}
		return false;
	}
	catch (...)
	{
		return false;
	}
}

#ifdef APPINFO_VDF_TESTING
void setBeforeScopedPublishHook(std::function<void()> hook)
{
	beforeScopedPublishHook() = std::move(hook);
}
#endif

} // namespace AppInfoVdf
