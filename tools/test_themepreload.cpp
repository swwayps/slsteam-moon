// Build: g++ -std=c++20 tools/test_themepreload.cpp -o /tmp/test_themepreload
//        && /tmp/test_themepreload
#include "../src/feats/themepreload.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

static int failures = 0;
#define CHECK(c, m) do { if (!(c)) { std::printf("FAIL: %s\n", m); ++failures; } } while (0)

static std::string read(const std::filesystem::path& path)
{
	std::ifstream f(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

static void write(const std::filesystem::path& path, const std::string& body)
{
	std::filesystem::create_directories(path.parent_path());
	std::ofstream(path, std::ios::binary | std::ios::trunc) << body;
}

int main()
{
	const std::string vanilla =
		"<!doctype html><head><script defer=\"defer\" src=\"/libraries/vendor.js\"></script>"
		"<script defer=\"defer\" src=\"/library.js\"></script></head><body></body>";
	auto [patched, err] = ThemePreload::patchHtml(vanilla);
	CHECK(err.empty(), "known Steam index is accepted");
	CHECK(patched.find(ThemePreload::kGuardStart) < patched.find("/libraries/vendor.js"),
	      "guard is parser-blocking before Valve's first script");
	CHECK(patched.find("/library.js") < patched.find(ThemePreload::kRuntimeStart),
	      "compiled runtime is deferred after library.js");

	auto [again, againErr] = ThemePreload::patchHtml(patched);
	CHECK(againErr.empty() && again == patched, "HTML patching is idempotent");
	auto [clean, cleanErr] = ThemePreload::cleanHtml(patched);
	CHECK(cleanErr.empty() && clean == vanilla, "cleanup restores the exact vanilla index");
	auto [bad, badErr] = ThemePreload::patchHtml("<html><script src=\"/other.js\"></script></html>");
	CHECK(!badErr.empty() && bad.empty(), "unknown layouts fail closed");
	auto [badSuffix, badSuffixErr] = ThemePreload::patchHtml("<html><script src=\"/library.js.bak\"></script></html>");
	CHECK(!badSuffixErr.empty() && badSuffix.empty(), "lookalike library.js suffix fails closed");

	// Dec 2026+ SteamUI uses ES module script tags with contenthash query strings.
	const std::string hashed =
		"<!doctype html><head><script>globalThis.CLSTAMP=\"11347972\";</script>"
		"<link rel=\"modulepreload\" href=\"/chunk~abc.js?contenthash=123\">"
		"<script type=\"module\" src=\"/library.js?contenthash=U-QAYmgs\"></script></head><body></body>";
	auto [patchedHashed, errHashed] = ThemePreload::patchHtml(hashed);
	CHECK(errHashed.empty(), "contenthash module library.js anchor is accepted");
	CHECK(patchedHashed.find(ThemePreload::kGuardStart) < patchedHashed.find("CLSTAMP"),
	      "guard precedes first inline script on contenthash layout");
	CHECK(patchedHashed.find("/library.js?contenthash=U-QAYmgs") < patchedHashed.find(ThemePreload::kRuntimeStart),
	      "compiled runtime is deferred after contenthash library.js");
	auto [cleanHashed, cleanHashedErr] = ThemePreload::cleanHtml(patchedHashed);
	CHECK(cleanHashedErr.empty() && cleanHashed == hashed,
	      "cleanup restores exact contenthash vanilla index");

	const auto root = std::filesystem::path("/tmp") /
		("lumen-native-theme-preload-" + std::to_string(getpid()));
	const auto stage = root / "stage";
	const auto ui = root / "steamui";
	std::filesystem::remove_all(root);
	write(stage / ThemePreload::kGuardFile, "guard-source");
	write(stage / ThemePreload::kRuntimeFile, "runtime-source");
	const auto theme = root / "theme";
	std::filesystem::create_directories(theme);
	write(stage / ThemePreload::kAssetPathFile, theme.string());
	write(ui / "index.html", vanilla);
	std::string publishErr;
	CHECK(ThemePreload::publish(stage, ui, publishErr), "staged theme publishes at webhelper exec");
	CHECK(publishErr.empty(), "successful publish has no error");
	CHECK(read(ui / ThemePreload::kGuardFile) == "guard-source", "guard copied after Steam verification");
	CHECK(read(ui / ThemePreload::kRuntimeFile) == "runtime-source", "runtime copied after Steam verification");
	CHECK(std::filesystem::is_symlink(ui / ThemePreload::kAssetLink),
	      "theme assets are exposed without copying binaries into the bootstrap");
	CHECK(std::filesystem::read_symlink(ui / ThemePreload::kAssetLink) == theme,
	      "native asset mount points at the staged active theme root");
	CHECK(read(ui / "index.html").find(ThemePreload::kGuardStart) != std::string::npos,
	      "live index is patched only at publish time");

	// Fork-safe prepared publish path (used inside la_symbind64 exec hooks on steamrt64).
	const auto uiPrepared = root / "steamui-prepared";
	write(uiPrepared / "index.html", vanilla);
	ThemePreload::PreparedPublish prepared;
	std::string prepErr;
	CHECK(!ThemePreload::preparePublish(prepared, "0", stage.c_str(), uiPrepared.c_str(), prepErr) &&
	      !prepared.active && prepErr.empty(),
	      "disabled theme preload leaves prepared state inactive with no error");
	CHECK(ThemePreload::preparePublish(prepared, "1", stage.c_str(), uiPrepared.c_str(), prepErr) &&
	      prepared.active && prepErr.empty(),
	      "preparePublish validates staged assets and arms prepared state");
	ThemePreload::PublishScratch scratch;
	CHECK(ThemePreload::publishPrepared(prepared, scratch),
	      "publishPrepared publishes staged theme using syscall-only path");
	CHECK(read(uiPrepared / ThemePreload::kGuardFile) == "guard-source",
	      "publishPrepared copies guard helper");
	CHECK(read(uiPrepared / ThemePreload::kRuntimeFile) == "runtime-source",
	      "publishPrepared copies runtime helper");
	CHECK(std::filesystem::read_symlink(uiPrepared / ThemePreload::kAssetLink) == theme,
	      "publishPrepared mounts active theme asset symlink");
	CHECK(read(uiPrepared / "index.html") == patched,
	      "publishPrepared output matches high-level patchHtml byte-for-byte");
	CHECK(ThemePreload::publishPrepared(prepared, scratch) &&
	      read(uiPrepared / "index.html") == patched,
	      "publishPrepared is idempotent across webhelper restarts");

	write(uiPrepared / "index.html", hashed);
	CHECK(ThemePreload::publishPrepared(prepared, scratch) &&
	      read(uiPrepared / "index.html") == patchedHashed,
	      "publishPrepared handles contenthash library.js identically to patchHtml");

	// Exec boundary matcher for steamrt64 webhelper invocations.
	char argSh[] = "/bin/sh";
	char argC[] = "-c";
	char argCmd[] = "exec ./steamwebhelper.sh --remote-debugging-port=8080";
	char* shArgv[] = {argSh, argC, argCmd, nullptr};
	CHECK(ThemePreload::isWebhelperExec("/bin/sh", shArgv),
	      "isWebhelperExec matches sh -c steamwebhelper.sh wrapper");
	char argBin[] = "./steamwebhelper";
	char* directArgv[] = {argBin, nullptr};
	CHECK(ThemePreload::isWebhelperExec("./steamwebhelper", directArgv),
	      "isWebhelperExec matches direct steamwebhelper exec");
	char argOther[] = "/usr/bin/xdg-open";
	char* otherArgv[] = {argOther, nullptr};
	CHECK(!ThemePreload::isWebhelperExec("/usr/bin/xdg-open", otherArgv),
	      "isWebhelperExec ignores unrelated child processes");

	std::filesystem::remove_all(root);
	if (failures) return 1;
	std::printf("ok - native SteamUI theme publish gate\n");
	return 0;
}
