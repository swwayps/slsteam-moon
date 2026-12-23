#pragma once

// Pure, side-effect-free helper for reading the user's default Steam Play
// compatibility tool out of a `config/config.vdf` text body.
//
// Steam stores the global "Default compatibility tool" (the dropdown under
// Settings -> Compatibility) as a CompatToolMapping entry keyed by the
// special app-id "0":
//
//     "CompatToolMapping"
//     {
//         "0"
//         {
//             "name"      "proton-cachyos"
//             "config"    ""
//             "priority"  "75"
//         }
//         ...
//     }
//
// When we register a windows-only AddedApp for Proton we want to honour that
// user choice instead of hard-coding Proton Experimental.  This header holds
// the text parsing so it can be unit-tested in isolation (see
// tools/test_compattool.cpp); the config.vdf read/write lives in
// appinfo_provision.cpp.

#include "pending_proton.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace CompatTool
{
	inline std::string toLowerAscii(std::string_view value)
	{
		std::string out;
		out.reserve(value.size());
		for (char c : value)
		{
			if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
			else out.push_back(c);
		}
		return out;
	}

	inline void addTrimmedLowerTool(std::unordered_set<std::string>& outLower,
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
		if (!token.empty())
			outLower.insert(toLowerAscii(token));
	}

	inline void addLowerCsvAliases(std::unordered_set<std::string>& outLower,
	                               std::string_view csv)
	{
		std::size_t i = 0;
		while (i < csv.size())
		{
			std::size_t j = csv.find(',', i);
			if (j == std::string_view::npos) j = csv.size();
			addTrimmedLowerTool(outLower, csv.substr(i, j - i));
			i = j + 1;
		}
	}

	// Find the matching close brace for the block whose opening '{' is at
	// `open`, ignoring braces inside quoted strings.  Returns the index of
	// the closing '}', or std::string::npos if unbalanced.
	inline std::size_t matchBrace(const std::string& s, std::size_t open)
	{
		if (open >= s.size() || s[open] != '{') return std::string::npos;
		int depth = 0;
		bool quoted = false;
		bool escaped = false;
		for (std::size_t i = open; i < s.size(); ++i)
		{
			const char c = s[i];
			if (quoted)
			{
				if (escaped) escaped = false;
				else if (c == '\\') escaped = true;
				else if (c == '"') quoted = false;
				continue;
			}
			if (c == '"') quoted = true;
			else if (c == '{') ++depth;
			else if (c == '}')
			{
				if (--depth == 0) return i;
			}
		}
		return std::string::npos;
	}

	// Read the quoted value that follows the `"name"` key inside the object
	// bracketed by [open, close].  Empty if absent.
	inline std::string readName(const std::string& s, std::size_t open, std::size_t close)
	{
		std::size_t namePos = s.find("\"name\"", open);
		if (namePos == std::string::npos || namePos >= close) return {};
		std::size_t q1 = s.find('"', namePos + 6); // opening quote of the value
		if (q1 == std::string::npos || q1 >= close) return {};
		std::size_t q2 = s.find('"', q1 + 1);
		if (q2 == std::string::npos || q2 >= close) return {};
		return s.substr(q1 + 1, q2 - q1 - 1);
	}

	// Position of the '{' opening the entry keyed `key` (quoted, e.g. "\"0\"")
	// inside the CompatToolMapping block, or npos. A key is followed by its
	// object brace, so the same digits used as a value do not match.
	inline std::size_t findMappingEntry(const std::string& content, const std::string& key)
	{
		const std::size_t mapPos = content.find("\"CompatToolMapping\"");
		if (mapPos == std::string::npos) return std::string::npos;
		const std::size_t mapBrace = content.find('{', mapPos);
		if (mapBrace == std::string::npos) return std::string::npos;
		const std::size_t mapEnd = matchBrace(content, mapBrace);
		if (mapEnd == std::string::npos) return std::string::npos;

		std::size_t k = mapBrace;
		while ((k = content.find(key, k)) != std::string::npos && k < mapEnd)
		{
			const std::size_t b = content.find_first_not_of(" \t\r\n", k + key.size());
			if (b != std::string::npos && b < mapEnd && content[b] == '{')
				return b;
			k += key.size();
		}
		return std::string::npos;
	}

	inline bool hasAppMapping(const std::string& content, std::uint32_t appId)
	{
		return findMappingEntry(content, "\"" + std::to_string(appId) + "\"")
			!= std::string::npos;
	}

	// Read the configured tool name for `appId` inside CompatToolMapping,
	// or "" when the entry is absent or unbalanced.
	inline std::string parseAppTool(const std::string& content, std::uint32_t appId)
	{
		const std::size_t b =
			findMappingEntry(content, "\"" + std::to_string(appId) + "\"");
		if (b == std::string::npos) return {};
		const std::size_t close = matchBrace(content, b);
		if (close == std::string::npos) return {};
		return readName(content, b, close);
	}

	// Parse every direct numeric child entry inside CompatToolMapping into
	// appId -> toolName (including key "0" when present).
	inline std::unordered_map<std::uint32_t, std::string> parseAllMappings(
		const std::string& content)
	{
		std::unordered_map<std::uint32_t, std::string> out;
		const std::size_t mapPos = content.find("\"CompatToolMapping\"");
		if (mapPos == std::string::npos) return out;
		const std::size_t mapBrace = content.find('{', mapPos);
		if (mapBrace == std::string::npos) return out;
		const std::size_t mapEnd = matchBrace(content, mapBrace);
		if (mapEnd == std::string::npos) return out;

		auto findQuoteEnd = [&](std::size_t openQuote, std::size_t limit) -> std::size_t
		{
			bool escaped = false;
			for (std::size_t i = openQuote + 1; i < limit; ++i)
			{
				if (escaped) { escaped = false; continue; }
				if (content[i] == '\\') { escaped = true; continue; }
				if (content[i] == '"') return i;
			}
			return std::string::npos;
		};

		std::size_t cur = mapBrace + 1;
		while (cur < mapEnd)
		{
			const std::size_t keyOpen = content.find('"', cur);
			if (keyOpen == std::string::npos || keyOpen >= mapEnd) break;
			const std::size_t keyClose = findQuoteEnd(keyOpen, mapEnd);
			if (keyClose == std::string::npos) break;
			const std::string_view key(
				content.data() + keyOpen + 1, keyClose - (keyOpen + 1));
			cur = keyClose + 1;
			while (cur < mapEnd && (content[cur] == ' ' || content[cur] == '\t' ||
			                        content[cur] == '\r' || content[cur] == '\n'))
			{
				++cur;
			}
			if (cur >= mapEnd) break;
			if (content[cur] == '{')
			{
				const std::size_t childEnd = matchBrace(content, cur);
				if (childEnd == std::string::npos || childEnd > mapEnd) break;
				std::uint32_t appId = 0;
				const auto parsed = std::from_chars(
					key.data(), key.data() + key.size(), appId, 10);
				if (parsed.ec == std::errc{} &&
				    parsed.ptr == key.data() + key.size())
				{
					out[appId] = readName(content, cur, childEnd);
				}
				cur = childEnd + 1;
			}
			else if (content[cur] == '"')
			{
				const std::size_t valClose = findQuoteEnd(cur, mapEnd);
				if (valClose == std::string::npos) break;
				cur = valClose + 1;
			}
			else
			{
				++cur;
			}
		}
		return out;
	}

	struct DirectEntrySpan
	{
		std::size_t keyOpen = std::string::npos;
		std::size_t openBrace = std::string::npos;
		std::size_t closeBrace = std::string::npos;
	};

	inline bool findDirectAppEntry(const std::string& content,
	                               std::uint32_t targetAppId,
	                               DirectEntrySpan& spanOut)
	{
		spanOut = {};
		const std::size_t mapPos = content.find("\"CompatToolMapping\"");
		if (mapPos == std::string::npos) return false;
		const std::size_t mapBrace = content.find('{', mapPos);
		if (mapBrace == std::string::npos) return false;
		const std::size_t mapEnd = matchBrace(content, mapBrace);
		if (mapEnd == std::string::npos) return false;

		auto findQuoteEnd = [&](std::size_t openQuote, std::size_t limit) -> std::size_t
		{
			bool escaped = false;
			for (std::size_t i = openQuote + 1; i < limit; ++i)
			{
				if (escaped) { escaped = false; continue; }
				if (content[i] == '\\') { escaped = true; continue; }
				if (content[i] == '"') return i;
			}
			return std::string::npos;
		};

		const std::string targetKey = std::to_string(targetAppId);
		std::size_t cur = mapBrace + 1;
		while (cur < mapEnd)
		{
			const std::size_t keyOpen = content.find('"', cur);
			if (keyOpen == std::string::npos || keyOpen >= mapEnd) break;
			const std::size_t keyClose = findQuoteEnd(keyOpen, mapEnd);
			if (keyClose == std::string::npos) break;
			const std::string_view key(
				content.data() + keyOpen + 1, keyClose - (keyOpen + 1));
			cur = keyClose + 1;
			while (cur < mapEnd && (content[cur] == ' ' || content[cur] == '\t' ||
			                        content[cur] == '\r' || content[cur] == '\n'))
				++cur;
			if (cur >= mapEnd) break;
			if (content[cur] == '{')
			{
				const std::size_t childEnd = matchBrace(content, cur);
				if (childEnd == std::string::npos || childEnd > mapEnd) break;
				if (key == targetKey)
				{
					spanOut.keyOpen = keyOpen;
					spanOut.openBrace = cur;
					spanOut.closeBrace = childEnd;
					return true;
				}
				cur = childEnd + 1;
			}
			else if (content[cur] == '"')
			{
				const std::size_t valClose = findQuoteEnd(cur, mapEnd);
				if (valClose == std::string::npos) break;
				cur = valClose + 1;
			}
			else
			{
				++cur;
			}
		}
		return false;
	}

	// Remove one direct per-app entry inside CompatToolMapping cleanly.
	inline bool removeAppMapping(std::string& content, std::uint32_t appId)
	{
		DirectEntrySpan span;
		if (!findDirectAppEntry(content, appId, span)) return false;

		std::size_t eraseStart = span.keyOpen;
		while (eraseStart > 0 &&
		       (content[eraseStart - 1] == ' ' || content[eraseStart - 1] == '\t'))
			--eraseStart;
		if (eraseStart > 0 && content[eraseStart - 1] == '\n')
		{
			--eraseStart;
			if (eraseStart > 0 && content[eraseStart - 1] == '\r')
				--eraseStart;
		}
		const std::size_t eraseEnd = span.closeBrace + 1;
		content.erase(eraseStart, eraseEnd - eraseStart);
		return true;
	}

	// Replace the `"name"` value inside an existing per-app CompatToolMapping entry.
	inline bool replaceAppToolName(std::string& content,
	                               std::uint32_t appId,
	                               std::string_view newTool)
	{
		DirectEntrySpan span;
		if (!findDirectAppEntry(content, appId, span)) return false;

		const std::size_t namePos = content.find("\"name\"", span.openBrace);
		if (namePos == std::string::npos || namePos >= span.closeBrace)
			return false;
		const std::size_t q1 = content.find('"', namePos + 6);
		if (q1 == std::string::npos || q1 >= span.closeBrace) return false;
		const std::size_t q2 = content.find('"', q1 + 1);
		if (q2 == std::string::npos || q2 >= span.closeBrace) return false;

		content.replace(q1 + 1, q2 - (q1 + 1), newTool.data(), newTool.size());
		return true;
	}

	// Extract all tool names and aliases declared in a compatibilitytool.vdf
	// text manifest (skipping `//` comments and quoted strings).
	inline bool parseCompatToolManifestNames(
		std::string_view vdfText,
		std::unordered_set<std::string>& outLower)
	{
		enum class Tok { String, OpenBrace, CloseBrace, End, Invalid };
		const char* p = vdfText.data();
		const char* end = vdfText.data() + vdfText.size();

		auto nextTok = [&](std::string& out) -> Tok
		{
			out.clear();
			while (p < end)
			{
				const char c = *p;
				if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
				{
					++p;
					continue;
				}
				if (c == '/' && p + 1 < end && p[1] == '/')
				{
					while (p < end && *p != '\n') ++p;
					continue;
				}
				break;
			}
			if (p >= end) return Tok::End;
			if (*p == '{') { ++p; return Tok::OpenBrace; }
			if (*p == '}') { ++p; return Tok::CloseBrace; }
			if (*p == '"')
			{
				++p;
				while (p < end)
				{
					const char c = *p++;
					if (c == '"') return Tok::String;
					if (c == '\\' && p < end)
					{
						out.push_back(*p++);
						continue;
					}
					out.push_back(c);
				}
				return Tok::Invalid;
			}
			while (p < end && *p != ' ' && *p != '\t' && *p != '\r' &&
			       *p != '\n' && *p != '{' && *p != '}' && *p != '"')
				out.push_back(*p++);
			return out.empty() ? Tok::Invalid : Tok::String;
		};

		auto skipObject = [&](auto&& self, unsigned int depth) -> bool
		{
			if (depth > 64) return false;
			std::string tok;
			while (true)
			{
				const Tok t = nextTok(tok);
				if (t == Tok::CloseBrace) return true;
				if (t != Tok::String) return false;
				const Tok vt = nextTok(tok);
				if (vt == Tok::String) continue;
				if (vt == Tok::OpenBrace)
				{
					if (!self(self, depth + 1)) return false;
					continue;
				}
				return false;
			}
		};

		const std::size_t before = outLower.size();
		std::string key;
		std::string val;
		// Walk the document looking for `"compat_tools" { "<tool>" { ... } }`.
		std::vector<int> braceStack; // 0 = normal, 1 = compat_tools, 2 = tool body
		while (true)
		{
			const Tok t = nextTok(key);
			if (t == Tok::End) break;
			if (t == Tok::CloseBrace)
			{
				if (!braceStack.empty()) braceStack.pop_back();
				continue;
			}
			if (t != Tok::String) return outLower.size() > before;

			const Tok vt = nextTok(val);
			const int curState = braceStack.empty() ? 0 : braceStack.back();
			if (vt == Tok::OpenBrace)
			{
				if (curState == 1)
				{
					addTrimmedLowerTool(outLower, key);
					braceStack.push_back(2);
				}
				else if (curState == 0 && toLowerAscii(key) == "compat_tools")
				{
					braceStack.push_back(1);
				}
				else if (curState == 2)
				{
					if (!skipObject(skipObject, 1))
						return outLower.size() > before;
				}
				else
				{
					braceStack.push_back(0);
				}
			}
			else if (vt == Tok::String)
			{
				if (curState == 2 && toLowerAscii(key) == "aliases")
					addLowerCsvAliases(outLower, val);
			}
			else
			{
				return outLower.size() > before;
			}
		}
		return outLower.size() > before;
	}

	struct PreinitReconcileStats
	{
		std::size_t added = 0;
		std::size_t cleared = 0;
		std::size_t updated = 0;
		std::string toolUsed;
	};

	// Decide whether preinit should write a per-app CompatToolMapping entry.
	// Pure non-Linux apps inherit Steam's global "0" default automatically when
	// one is configured; pinning them at priority 250 would freeze a snapshot
	// of a tool name that breaks if that tool is later renamed or removed.
	inline bool shouldWritePreinitMapping(
		AppInfoProvision::ProtonNeed need,
		bool hasExistingMapping,
		std::string_view defaultTool) noexcept
	{
		if (need == AppInfoProvision::ProtonNeed::None || hasExistingMapping)
			return false;
		if (need == AppInfoProvision::ProtonNeed::DefaultOrOverride &&
		    !defaultTool.empty())
		{
			return false;
		}
		return true;
	}

	// Return the user's default compatibility-tool name from a config.vdf
	// body, or "" if Steam Play has no default tool set (or the file shape is
	// unexpected).  Robust against partial/malformed input.
	inline std::string parseDefaultTool(const std::string& content)
	{
		// The global default is the standalone "0" key.
		return parseAppTool(content, 0);
	}

	// Pure preinit reconciliation of config.vdf's CompatToolMapping block.
	// - When `knownToolsLower` is non-empty (AppID 891390 + local manifests
	//   loaded cleanly), any managed per-app mapping pointing to an absent tool
	//   is healed before Steam opens config.vdf: cleared back to Steam's global
	//   default for pure non-Linux/native apps, or updated to the valid global
	//   tool for hybrid Linux-dropped apps.
	// - Valid existing per-app mappings are always preserved untouched.
	// - When `knownToolsLower` is empty (fail-closed), existing mappings are
	//   left untouched and only missing required mappings are inserted.
	inline bool reconcilePreinitConfig(
		std::string& content,
		const std::unordered_map<std::uint32_t, AppInfoProvision::ProtonNeed>& needs,
		const std::unordered_set<std::string>& knownToolsLower,
		PreinitReconcileStats* statsOut = nullptr)
	{
		PreinitReconcileStats stats;
		if (needs.empty())
		{
			if (statsOut) *statsOut = stats;
			return false;
		}

		const std::string defaultTool = parseDefaultTool(content);
		const bool hasKnownSet = !knownToolsLower.empty();
		const bool defaultRegistered =
			hasKnownSet && !defaultTool.empty() &&
			knownToolsLower.count(toLowerAscii(defaultTool)) != 0;
		const bool fallbackRegistered =
			hasKnownSet && knownToolsLower.count("proton_experimental") != 0;

		std::string insertTool;
		if (!defaultTool.empty() && (!hasKnownSet || defaultRegistered))
			insertTool = defaultTool;
		else if (!hasKnownSet || fallbackRegistered)
			insertTool = "proton_experimental";
		stats.toolUsed = insertTool;

		std::vector<std::uint32_t> sortedIds;
		sortedIds.reserve(needs.size());
		for (const auto& kv : needs)
			if (kv.first != 0) sortedIds.push_back(kv.first);
		std::sort(sortedIds.begin(), sortedIds.end());

		std::vector<std::uint32_t> toInsert;
		for (const std::uint32_t appId : sortedIds)
		{
			const AppInfoProvision::ProtonNeed need = needs.at(appId);
			DirectEntrySpan span;
			if (findDirectAppEntry(content, appId, span))
			{
				if (!hasKnownSet) continue;
				const std::string configured =
					readName(content, span.openBrace, span.closeBrace);
				if (configured.empty() ||
				    knownToolsLower.count(toLowerAscii(configured)) != 0)
				{
					continue;
				}
				if (need == AppInfoProvision::ProtonNeed::ExplicitOverride)
				{
					if (!insertTool.empty() &&
					    replaceAppToolName(content, appId, insertTool))
					{
						++stats.updated;
					}
				}
				else if (need == AppInfoProvision::ProtonNeed::DefaultOrOverride)
				{
					if (defaultRegistered)
					{
						if (removeAppMapping(content, appId))
							++stats.cleared;
					}
					else if (!insertTool.empty() &&
					         replaceAppToolName(content, appId, insertTool))
					{
						++stats.updated;
					}
				}
				else
				{
					if (removeAppMapping(content, appId))
						++stats.cleared;
				}
				continue;
			}

			if (shouldWritePreinitMapping(need, false, defaultTool) &&
			    !insertTool.empty())
			{
				toInsert.push_back(appId);
			}
		}

		if (!toInsert.empty())
		{
			std::size_t mapPos = content.find("\"CompatToolMapping\"");
			std::size_t mapBrace = std::string::npos;
			if (mapPos != std::string::npos)
			{
				mapBrace = content.find('{', mapPos);
			}
			else
			{
				const auto steamPos = content.find("\"Steam\"");
				if (steamPos != std::string::npos)
				{
					const auto steamBrace = content.find('{', steamPos);
					if (steamBrace != std::string::npos)
					{
						const std::string block =
							"\n\t\t\t\t\t\"CompatToolMapping\"\n\t\t\t\t\t{\n\t\t\t\t\t}";
						content.insert(steamBrace + 1, block);
						mapPos = content.find("\"CompatToolMapping\"");
						mapBrace = content.find('{', mapPos);
					}
				}
			}
			if (mapBrace != std::string::npos)
			{
				for (const std::uint32_t appId : toInsert)
				{
					const std::string key = "\"" + std::to_string(appId) + "\"";
					const std::string entry =
						"\n\t\t\t\t\t\t" + key + "\n\t\t\t\t\t\t{\n"
						"\t\t\t\t\t\t\t\"name\"\t\t\"" + insertTool + "\"\n"
						"\t\t\t\t\t\t\t\"config\"\t\t\"\"\n"
						"\t\t\t\t\t\t\t\"priority\"\t\t\"250\"\n"
						"\t\t\t\t\t\t}";
					content.insert(mapBrace + 1, entry);
					++stats.added;
				}
			}
		}

		if (statsOut) *statsOut = stats;
		return stats.added != 0 || stats.cleared != 0 || stats.updated != 0;
	}
}
