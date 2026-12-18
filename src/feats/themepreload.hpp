#pragma once

// Publish Lumen's already-compiled theme bootstrap at the one safe point in a
// Steam boot: inside the existing exec interposer, after Steam's updater has
// verified/extracted the client and immediately before steamwebhelper starts.
// Nothing here parses theme metadata or runs in the steady state. The wrapper
// opts in with environment paths only for an active custom theme.
//
// Like CefPort::publishPrepared, the exec-boundary path (publishPrepared) runs
// in a fork child right before exec (or in the spawning thread for posix_spawn)
// where another thread of the parent may have held allocator or logger locks at
// fork time: preparePublish runs once in setup() and publishPrepared uses only
// fixed buffers and plain POSIX system calls.

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ThemePreload
{
	inline constexpr const char* kGuardStart = "<!-- lumen-theme-preload:start -->";
	inline constexpr const char* kGuardEnd = "<!-- lumen-theme-preload:end -->";
	inline constexpr const char* kRuntimeStart = "<!-- lumen-theme-runtime:start -->";
	inline constexpr const char* kRuntimeEnd = "<!-- lumen-theme-runtime:end -->";
	inline constexpr const char* kGuardFile = "lumen-theme-preload.js";
	inline constexpr const char* kRuntimeFile = "lumen-theme-runtime.js";
	inline constexpr const char* kAssetPathFile = "lumen-theme-assets.path";
	inline constexpr const char* kAssetLink = "lumen-theme-assets";

	inline constexpr std::size_t kMaxPath = 1024;
	inline constexpr std::size_t kTempSuffixReserve = 32; // ".tmp.lumen.<pid>\0"

	inline bool readFile(const std::filesystem::path& path, std::string& out)
	{
		std::ifstream f(path, std::ios::binary);
		if (!f) return false;
		out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
		return static_cast<bool>(f) || f.eof();
	}

	inline bool atomicWrite(const std::filesystem::path& path, const std::string& body,
	                        std::string& error)
	{
		const auto temp = path.string() + ".tmp.lumen." + std::to_string(::getpid());
		{
			std::ofstream f(temp, std::ios::binary | std::ios::trunc);
			if (!f || !(f << body))
			{
				error = "could not write " + temp;
				std::error_code ignored;
				std::filesystem::remove(temp, ignored);
				return false;
			}
		}
		std::error_code ec;
		std::filesystem::rename(temp, path, ec);
		if (ec)
		{
			error = "could not replace " + path.string() + ": " + ec.message();
			std::filesystem::remove(temp, ec);
			return false;
		}
		return true;
	}

	inline bool atomicAssetLink(const std::filesystem::path& link,
	                            const std::filesystem::path& target,
	                            std::string& error)
	{
		std::error_code ec;
		if (!target.is_absolute() || !std::filesystem::is_directory(target, ec) || ec)
		{
			error = "staged Lumen theme asset root is not an absolute directory";
			return false;
		}
		const auto status = std::filesystem::symlink_status(link, ec);
		if (!ec && std::filesystem::is_symlink(status))
		{
			const auto current = std::filesystem::read_symlink(link, ec);
			if (!ec && current == target) return true;
		}
		else if (!ec && std::filesystem::exists(status))
		{
			error = "SteamUI theme asset path is not a symlink";
			return false;
		}
		ec.clear();
		const auto temp = std::filesystem::path(link.string() + ".tmp.lumen." +
		                                       std::to_string(::getpid()));
		std::filesystem::remove(temp, ec);
		ec.clear();
		std::filesystem::create_directory_symlink(target, temp, ec);
		if (ec)
		{
			error = "could not create SteamUI theme asset link: " + ec.message();
			return false;
		}
		std::filesystem::rename(temp, link, ec);
		if (ec)
		{
			error = "could not publish SteamUI theme asset link: " + ec.message();
			std::filesystem::remove(temp, ec);
			return false;
		}
		return true;
	}

	inline bool removeBlock(std::string& body, const std::string& first,
	                        const std::string& last, std::string& error)
	{
		while (true)
		{
			const auto begin = body.find(first);
			if (begin == std::string::npos) return true;
			const auto end = body.find(last, begin + first.size());
			if (end == std::string::npos)
			{
				error = "unterminated Lumen theme marker";
				return false;
			}
			body.erase(begin, end + last.size() - begin);
		}
	}

	inline std::pair<std::string, std::string> cleanHtml(const std::string& original)
	{
		std::string body = original;
		std::string error;
		if (!removeBlock(body, kGuardStart, kGuardEnd, error) ||
		    !removeBlock(body, kRuntimeStart, kRuntimeEnd, error))
		{
			return {"", error};
		}
		return {body, ""};
	}

	inline std::pair<std::string, std::string> patchHtml(const std::string& original)
	{
		auto [body, error] = cleanHtml(original);
		if (!error.empty()) return {"", error};

		const auto firstScript = body.find("<script");
		auto findLibrarySrc = [&](const std::string& s) -> std::size_t {
			constexpr const char kPrefix[] = "src=\"/library.js";
			constexpr std::size_t kPrefixLen = sizeof(kPrefix) - 1;
			std::size_t pos = 0;
			while ((pos = s.find(kPrefix, pos)) != std::string::npos)
			{
				const std::size_t after = pos + kPrefixLen;
				if (after < s.size() && (s[after] == '"' || s[after] == '?'))
					return pos;
				pos = after;
			}
			return std::string::npos;
		};
		const auto librarySrc = findLibrarySrc(body);
		if (firstScript == std::string::npos || librarySrc == std::string::npos)
			return {"", "SteamUI index anchors were not recognized"};
		const auto libraryOpen = body.rfind("<script", librarySrc);
		const auto libraryCloseStart = body.find("</script>", librarySrc);
		if (libraryOpen == std::string::npos || libraryCloseStart == std::string::npos)
			return {"", "SteamUI library.js tag is incomplete"};
		const auto libraryClose = libraryCloseStart + std::string("</script>").size();

		const std::string guard = std::string(kGuardStart) +
			"<script src=\"/" + kGuardFile + "\"></script>" + kGuardEnd;
		const std::string runtime = std::string(kRuntimeStart) +
			"<script defer=\"defer\" src=\"/" + kRuntimeFile + "\"></script>" +
			kRuntimeEnd;
		body.insert(libraryClose, runtime);
		body.insert(firstScript, guard);
		return {body, ""};
	}

	inline bool publish(const std::filesystem::path& staging,
	                    const std::filesystem::path& steamui, std::string& error)
	{
		std::string guard;
		std::string runtime;
		std::string assetPath;
		std::string index;
		if (!readFile(staging / kGuardFile, guard) ||
		    !readFile(staging / kRuntimeFile, runtime) ||
		    !readFile(staging / kAssetPathFile, assetPath))
		{
			error = "staged Lumen theme helpers are missing";
			return false;
		}
		while (!assetPath.empty() && (assetPath.back() == '\n' || assetPath.back() == '\r'))
			assetPath.pop_back();
		if (!readFile(steamui / "index.html", index))
		{
			error = "SteamUI index.html is missing";
			return false;
		}
		auto [patched, patchError] = patchHtml(index);
		if (!patchError.empty())
		{
			error = patchError;
			return false;
		}

		// Publish dependencies first; index.html is the atomic commit point.
		if (!atomicWrite(steamui / kGuardFile, guard, error) ||
		    !atomicWrite(steamui / kRuntimeFile, runtime, error) ||
		    !atomicAssetLink(steamui / kAssetLink,
		                     std::filesystem::path(assetPath), error) ||
		    !atomicWrite(steamui / "index.html", patched, error))
			return false;
		return true;
	}

	// ── fork-safe exec-boundary publish ────────────────────────────────────

	struct PreparedPublish
	{
		bool active = false;
		char stagingGuardPath[kMaxPath] = {};
		char stagingRuntimePath[kMaxPath] = {};
		char assetTarget[kMaxPath] = {};
		char uiGuardPath[kMaxPath] = {};
		char uiRuntimePath[kMaxPath] = {};
		char uiAssetLinkPath[kMaxPath] = {};
		char uiIndexPath[kMaxPath] = {};
	};

	struct PublishScratch
	{
		static constexpr std::size_t kMaxIndexBytes = 65536;
		char raw[kMaxIndexBytes] = {};
		char clean[kMaxIndexBytes] = {};
		char patched[kMaxIndexBytes + 512] = {};
		char copyBuf[4096] = {};
	};

	inline bool isWebhelperExec(const char* path, char* const argv[]) noexcept
	{
		if (path && std::strstr(path, "steamwebhelper") != nullptr)
			return true;
		if (!argv) return false;
		for (std::size_t i = 0; argv[i] != nullptr; ++i)
		{
			if (std::strstr(argv[i], "steamwebhelper") != nullptr)
				return true;
		}
		return false;
	}

	inline bool copyBoundedPath(const std::string& src, char* dst, std::size_t cap,
	                            std::size_t reserve = 1) noexcept
	{
		if (src.empty() || src.size() + reserve > cap)
			return false;
		std::memcpy(dst, src.c_str(), src.size() + 1);
		return true;
	}

	// Prepare paths once in setup() (parent process). Returns false with empty
	// error when theme preloading is not enabled; returns false with a non-empty
	// error when enabled but staged inputs are invalid.
	inline bool preparePublish(PreparedPublish& out,
	                           const char* activeEnv,
	                           const char* stagingEnv,
	                           const char* steamuiEnv,
	                           std::string& error)
	{
		out = {};
		error.clear();
		if (!activeEnv || std::strcmp(activeEnv, "1") != 0 ||
		    !stagingEnv || !*stagingEnv || !steamuiEnv || !*steamuiEnv)
		{
			return false;
		}

		const std::filesystem::path staging(stagingEnv);
		const std::filesystem::path steamui(steamuiEnv);
		std::error_code ec;
		if (!std::filesystem::is_regular_file(staging / kGuardFile, ec) || ec ||
		    !std::filesystem::is_regular_file(staging / kRuntimeFile, ec) || ec)
		{
			error = "staged Lumen theme helpers are missing";
			return false;
		}
		std::string assetPath;
		if (!readFile(staging / kAssetPathFile, assetPath))
		{
			error = "staged Lumen theme asset path is missing";
			return false;
		}
		while (!assetPath.empty() && (assetPath.back() == '\n' || assetPath.back() == '\r'))
			assetPath.pop_back();
		const std::filesystem::path target(assetPath);
		if (!target.is_absolute() || !std::filesystem::is_directory(target, ec) || ec)
		{
			error = "staged Lumen theme asset root is not an absolute directory";
			return false;
		}

		if (!copyBoundedPath((staging / kGuardFile).string(), out.stagingGuardPath, sizeof(out.stagingGuardPath)) ||
		    !copyBoundedPath((staging / kRuntimeFile).string(), out.stagingRuntimePath, sizeof(out.stagingRuntimePath)) ||
		    !copyBoundedPath(assetPath, out.assetTarget, sizeof(out.assetTarget)) ||
		    !copyBoundedPath((steamui / kGuardFile).string(), out.uiGuardPath, sizeof(out.uiGuardPath), kTempSuffixReserve) ||
		    !copyBoundedPath((steamui / kRuntimeFile).string(), out.uiRuntimePath, sizeof(out.uiRuntimePath), kTempSuffixReserve) ||
		    !copyBoundedPath((steamui / kAssetLink).string(), out.uiAssetLinkPath, sizeof(out.uiAssetLinkPath), kTempSuffixReserve) ||
		    !copyBoundedPath((steamui / "index.html").string(), out.uiIndexPath, sizeof(out.uiIndexPath), kTempSuffixReserve))
		{
			out = {};
			error = "theme preload path exceeds buffer limit";
			return false;
		}

		out.active = true;
		return true;
	}

	namespace detail
	{
		inline constexpr std::size_t kNpos = static_cast<std::size_t>(-1);

		inline bool makeTempPath(const char* base, char* out, std::size_t cap) noexcept
		{
			const std::size_t baseLen = std::strlen(base);
			constexpr const char kSuffix[] = ".tmp.lumen.";
			constexpr std::size_t kSuffixLen = sizeof(kSuffix) - 1;
			char digits[16];
			std::size_t count = 0;
			for (unsigned long pid = static_cast<unsigned long>(::getpid());
			     count == 0 || pid != 0; pid /= 10)
			{
				digits[count++] = static_cast<char>('0' + pid % 10);
			}
			if (baseLen + kSuffixLen + count + 1 > cap)
				return false;
			std::size_t pos = 0;
			std::memcpy(out + pos, base, baseLen);
			pos += baseLen;
			std::memcpy(out + pos, kSuffix, kSuffixLen);
			pos += kSuffixLen;
			while (count > 0)
				out[pos++] = digits[--count];
			out[pos] = '\0';
			return true;
		}

		inline bool writeAllFd(int fd, const char* data, std::size_t len) noexcept
		{
			for (std::size_t done = 0; done < len;)
			{
				const ssize_t n = ::write(fd, data + done, len - done);
				if (n < 0)
				{
					if (errno == EINTR) continue;
					return false;
				}
				if (n == 0) return false;
				done += static_cast<std::size_t>(n);
			}
			return true;
		}

		inline bool readAllFile(const char* path, char* buf, std::size_t cap,
		                        std::size_t& outLen) noexcept
		{
			outLen = 0;
			const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
			if (fd < 0) return false;
			bool ok = true;
			while (true)
			{
				if (outLen >= cap)
				{
					// File exceeds our fixed buffer; fail closed rather than truncate.
					ok = false;
					break;
				}
				const ssize_t n = ::read(fd, buf + outLen, cap - outLen);
				if (n < 0)
				{
					if (errno == EINTR) continue;
					ok = false;
					break;
				}
				if (n == 0) break;
				outLen += static_cast<std::size_t>(n);
			}
			if (::close(fd) != 0) ok = false;
			return ok;
		}

		inline bool atomicWriteRaw(const char* path, const char* data, std::size_t len) noexcept
		{
			char tmp[kMaxPath];
			if (!makeTempPath(path, tmp, sizeof(tmp))) return false;
			const int fd = ::open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
			if (fd < 0) return false;
			bool ok = writeAllFd(fd, data, len);
			ok = (::close(fd) == 0) && ok;
			if (ok && ::rename(tmp, path) == 0) return true;
			::unlink(tmp);
			return false;
		}

		inline bool atomicCopyRaw(const char* src, const char* dst,
		                          char* copyBuf, std::size_t copyCap) noexcept
		{
			const int inFd = ::open(src, O_RDONLY | O_CLOEXEC);
			if (inFd < 0) return false;
			char tmp[kMaxPath];
			if (!makeTempPath(dst, tmp, sizeof(tmp)))
			{
				::close(inFd);
				return false;
			}
			const int outFd = ::open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
			if (outFd < 0)
			{
				::close(inFd);
				return false;
			}
			bool ok = true;
			while (ok)
			{
				const ssize_t n = ::read(inFd, copyBuf, copyCap);
				if (n < 0)
				{
					if (errno == EINTR) continue;
					ok = false;
					break;
				}
				if (n == 0) break;
				ok = writeAllFd(outFd, copyBuf, static_cast<std::size_t>(n));
			}
			::close(inFd);
			ok = (::close(outFd) == 0) && ok;
			if (ok && ::rename(tmp, dst) == 0) return true;
			::unlink(tmp);
			return false;
		}

		inline bool atomicAssetLinkRaw(const char* link, const char* target) noexcept
		{
			if (!target || target[0] != '/') return false;
			struct stat st{};
			if (::stat(target, &st) != 0 || !S_ISDIR(st.st_mode))
				return false;

			struct stat lst{};
			if (::lstat(link, &lst) == 0)
			{
				if (S_ISLNK(lst.st_mode))
				{
					char current[kMaxPath];
					const ssize_t n = ::readlink(link, current, sizeof(current) - 1);
					if (n >= 0)
					{
						current[n] = '\0';
						if (std::strcmp(current, target) == 0)
							return true;
					}
				}
				else
				{
					// Existing non-symlink at link path: fail closed.
					return false;
				}
			}
			else if (errno != ENOENT)
			{
				return false;
			}

			char tmp[kMaxPath];
			if (!makeTempPath(link, tmp, sizeof(tmp))) return false;
			::unlink(tmp);
			if (::symlink(target, tmp) != 0)
				return false;
			if (::rename(tmp, link) == 0)
				return true;
			::unlink(tmp);
			return false;
		}

		inline std::size_t findBytes(const char* hay, std::size_t hayLen,
		                             const char* needle, std::size_t needleLen,
		                             std::size_t start) noexcept
		{
			if (needleLen == 0 || start > hayLen || needleLen > hayLen - start)
				return kNpos;
			const std::size_t limit = hayLen - needleLen;
			for (std::size_t i = start; i <= limit; ++i)
			{
				if (hay[i] == needle[0] && std::memcmp(hay + i, needle, needleLen) == 0)
					return i;
			}
			return kNpos;
		}

		inline std::size_t rfindBytes(const char* hay, std::size_t endPos,
		                              const char* needle, std::size_t needleLen) noexcept
		{
			if (needleLen == 0 || needleLen > endPos)
				return kNpos;
			for (std::size_t i = endPos - needleLen + 1; i > 0; --i)
			{
				const std::size_t pos = i - 1;
				if (hay[pos] == needle[0] && std::memcmp(hay + pos, needle, needleLen) == 0)
					return pos;
			}
			return kNpos;
		}

		inline bool removeBlockRaw(char* body, std::size_t& len,
		                           const char* first, const char* last) noexcept
		{
			const std::size_t firstLen = std::strlen(first);
			const std::size_t lastLen = std::strlen(last);
			while (true)
			{
				const std::size_t begin = findBytes(body, len, first, firstLen, 0);
				if (begin == kNpos) return true;
				const std::size_t end = findBytes(body, len, last, lastLen, begin + firstLen);
				if (end == kNpos) return false;
				const std::size_t tail = end + lastLen;
				std::memmove(body + begin, body + tail, len - tail);
				len -= (tail - begin);
			}
		}

		inline bool appendBytes(char* out, std::size_t cap, std::size_t& pos,
		                        const char* data, std::size_t len) noexcept
		{
			if (len > cap || pos > cap - len) return false;
			if (len > 0) std::memcpy(out + pos, data, len);
			pos += len;
			return true;
		}

		inline bool appendCStr(char* out, std::size_t cap, std::size_t& pos,
		                       const char* s) noexcept
		{
			return appendBytes(out, cap, pos, s, std::strlen(s));
		}

		inline bool patchHtmlRaw(const char* in, std::size_t inLen,
		                         char* cleanBuf, std::size_t cleanCap,
		                         char* outBuf, std::size_t outCap,
		                         std::size_t& outLen) noexcept
		{
			outLen = 0;
			if (inLen > cleanCap) return false;
			if (inLen > 0) std::memcpy(cleanBuf, in, inLen);
			std::size_t cleanLen = inLen;
			if (!removeBlockRaw(cleanBuf, cleanLen, kGuardStart, kGuardEnd) ||
			    !removeBlockRaw(cleanBuf, cleanLen, kRuntimeStart, kRuntimeEnd))
			{
				return false;
			}

			constexpr const char kScriptOpen[] = "<script";
			constexpr const char kLibraryPrefix[] = "src=\"/library.js";
			constexpr std::size_t kLibraryPrefixLen = sizeof(kLibraryPrefix) - 1;
			constexpr const char kScriptClose[] = "</script>";
			const std::size_t firstScript = findBytes(cleanBuf, cleanLen, kScriptOpen, sizeof(kScriptOpen) - 1, 0);
			std::size_t librarySrc = kNpos;
			for (std::size_t searchPos = 0; ;)
			{
				const std::size_t hit = findBytes(cleanBuf, cleanLen, kLibraryPrefix, kLibraryPrefixLen, searchPos);
				if (hit == kNpos) break;
				const std::size_t after = hit + kLibraryPrefixLen;
				if (after < cleanLen && (cleanBuf[after] == '"' || cleanBuf[after] == '?'))
				{
					librarySrc = hit;
					break;
				}
				searchPos = after;
			}
			if (firstScript == kNpos || librarySrc == kNpos)
				return false;
			const std::size_t libraryOpen = rfindBytes(cleanBuf, librarySrc, kScriptOpen, sizeof(kScriptOpen) - 1);
			const std::size_t libraryCloseStart = findBytes(cleanBuf, cleanLen, kScriptClose, sizeof(kScriptClose) - 1, librarySrc);
			if (libraryOpen == kNpos || libraryCloseStart == kNpos)
				return false;
			const std::size_t libraryClose = libraryCloseStart + (sizeof(kScriptClose) - 1);
			if (firstScript > libraryClose)
				return false;

			std::size_t pos = 0;
			if (!appendBytes(outBuf, outCap, pos, cleanBuf, firstScript) ||
			    !appendCStr(outBuf, outCap, pos, kGuardStart) ||
			    !appendCStr(outBuf, outCap, pos, "<script src=\"/") ||
			    !appendCStr(outBuf, outCap, pos, kGuardFile) ||
			    !appendCStr(outBuf, outCap, pos, "\"></script>") ||
			    !appendCStr(outBuf, outCap, pos, kGuardEnd) ||
			    !appendBytes(outBuf, outCap, pos, cleanBuf + firstScript, libraryClose - firstScript) ||
			    !appendCStr(outBuf, outCap, pos, kRuntimeStart) ||
			    !appendCStr(outBuf, outCap, pos, "<script defer=\"defer\" src=\"/") ||
			    !appendCStr(outBuf, outCap, pos, kRuntimeFile) ||
			    !appendCStr(outBuf, outCap, pos, "\"></script>") ||
			    !appendCStr(outBuf, outCap, pos, kRuntimeEnd) ||
			    !appendBytes(outBuf, outCap, pos, cleanBuf + libraryClose, cleanLen - libraryClose))
			{
				return false;
			}
			outLen = pos;
			return true;
		}
	}

	// Fork-safe publish invoked right before steamwebhelper exec.
	inline bool publishPrepared(const PreparedPublish& pub, PublishScratch& scratch) noexcept
	{
		if (!pub.active) return false;
		std::size_t rawLen = 0;
		if (!detail::readAllFile(pub.uiIndexPath, scratch.raw, sizeof(scratch.raw), rawLen))
			return false;
		std::size_t patchedLen = 0;
		if (!detail::patchHtmlRaw(scratch.raw, rawLen,
		                          scratch.clean, sizeof(scratch.clean),
		                          scratch.patched, sizeof(scratch.patched),
		                          patchedLen))
		{
			return false;
		}
		// Publish dependencies first; index.html is the atomic commit point.
		if (!detail::atomicCopyRaw(pub.stagingGuardPath, pub.uiGuardPath,
		                           scratch.copyBuf, sizeof(scratch.copyBuf)) ||
		    !detail::atomicCopyRaw(pub.stagingRuntimePath, pub.uiRuntimePath,
		                           scratch.copyBuf, sizeof(scratch.copyBuf)) ||
		    !detail::atomicAssetLinkRaw(pub.uiAssetLinkPath, pub.assetTarget) ||
		    !detail::atomicWriteRaw(pub.uiIndexPath, scratch.patched, patchedLen))
		{
			return false;
		}
		return true;
	}
}
