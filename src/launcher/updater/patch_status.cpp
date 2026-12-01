#include "std_include.hpp"
#include "patch_status.hpp"

#include "patch_channel.hpp"
#include "release_source.hpp"
#include "tools/tool_install.hpp"
#include "launcher_update.hpp"
#include "muac/runtime_update.hpp"

#include <utils/flags.hpp>
#include <utils/cryptography.hpp>
#include <utils/http.hpp>
#include <utils/logger.hpp>
#include <utils/string.hpp>

#include <chrono>
#include <cstddef>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "version.lib")

namespace patch_status
{
    namespace
    {
        using clock = std::chrono::steady_clock;

        std::vector<std::byte> version_info(const std::filesystem::path& file)
        {
            DWORD ignored = 0;
            const auto size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
            std::vector<std::byte> data(size);
            if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()))
                return {};
            return data;
        }

        // A successful check holds for an hour; a failed one is retried sooner.
        constexpr auto recheck_after = std::chrono::hours(1);
        constexpr auto retry_after = std::chrono::minutes(10);

        // The file a patch release must carry for client_updater to install it (the release's
        // workflow uploads it last): until it is there, the release isn't offered.
        constexpr auto patch_manifest_name = "ultimate-legends.json";

        struct release_check
        {
            bool checking = false;
            std::optional<clock::time_point> checked;
            bool failed = false;
            std::string version; // empty until a check found a release
            std::string page;
            bool from_cache = false; // Beta: GitHub couldn't be asked; the last release found
            std::string error;
        };

        std::mutex mutex_;
        std::unordered_map<std::string, release_check> checks_; // by release URL (Stable) or "<repo>|beta"
        std::uint64_t generation_{};

        rapidjson::Value make_string(const std::string& text, rapidjson::Document::AllocatorType& allocator)
        {
            rapidjson::Value value{};
            value.SetString(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator);
            return value;
        }

        std::string json_string(const rapidjson::Value& object, const char* key)
        {
            if (!object.IsObject())
            {
                return {};
            }
            const auto member = object.FindMember(key);
            return member != object.MemberEnd() && member->value.IsString() ? member->value.GetString() : std::string{};
        }

        // A release version ("1.2.0", "1.8.0-beta.1"), which compare_versions() orders exactly.
        bool is_release_version(const std::string& version)
        {
            return version.size() <= 32 && release_channel::is_version(version);
        }

        // GitHub's latest release of the patch: its version (the tag without its "v") and page, when
        // the release carries the patch manifest.
        bool fetch_latest(const std::string& url, std::string& version, std::string& page)
        {
            const utils::http::headers headers{
                {"Accept", "application/vnd.github+json"},
                {"User-Agent", "ultimate-legends-launcher"},
                {"X-GitHub-Api-Version", "2022-11-28"},
            };
            const auto result = utils::http::get_data(url, {}, headers, {}, 15, 1);
            if (!result || result->code != CURLE_OK || result->response_code != 200)
            {
                const std::string reason = !result ? "no connection"
                                           : result->code != CURLE_OK ? curl_easy_strerror(result->code)
                                                                      : std::format("HTTP {}", result->response_code);
                utils::logger::write("Patch release check failed: {} ({})", url, reason);
                return false;
            }

            rapidjson::Document document;
            document.Parse(result->buffer.data(), result->buffer.size());
            if (document.HasParseError() || !document.IsObject())
            {
                utils::logger::write("Patch release check: {} isn't a release", url);
                return false;
            }

            const auto tag = json_string(document, "tag_name");
            const auto tag_version = tag.starts_with('v') || tag.starts_with('V') ? tag.substr(1) : tag;
            if (!is_release_version(tag_version))
            {
                utils::logger::write("Patch release check: tag {} is not a plain version number", tag);
                return false;
            }

            auto published = false;
            if (document.HasMember("assets") && document["assets"].IsArray())
            {
                for (const auto& asset : document["assets"].GetArray())
                {
                    published = published || json_string(asset, "name") == patch_manifest_name;
                }
            }
            if (!published)
            {
                utils::logger::write("Patch release check: {} has no {} (yet)", tag, patch_manifest_name);
                return false;
            }

            version = tag_version;
            page = json_string(document, "html_url");
            if (!page.starts_with("https://"))
            {
                page.clear();
            }
            return true;
        }

        // Starts a background check when none is running and the last one is stale: the update channel's
        // release of `repo` (release_source, with its last choice when GitHub can't be asked), else `url`
        // (a patch without a repository: GitHub's releases/latest). Called with mutex_ held.
        void check_if_stale(const std::string& key, const std::string& url, const std::string& repo, const release_channel::channel channel,
                            release_check& check)
        {
            const auto now = clock::now();
            if (check.checking || (check.checked && now - *check.checked < (check.failed ? retry_after : recheck_after)))
            {
                return;
            }

            check.checking = true;
            const auto generation = generation_;
            std::thread([key, url, repo, channel, generation]
            {
                std::string version;
                std::string page;
                std::string error;
                auto from_cache = false;
                auto ok = false;
                if (repo.empty())
                {
                    ok = fetch_latest(url, version, page);
                }
                else
                {
                    const bool classic = repo == "ChronoRixun/muac-fix";
                    const auto outcome = release_source::resolve(repo, channel, {classic ? "muac-setup.json" : patch_manifest_name});
                    ok = outcome.chosen.has_value();
                    if (ok)
                    {
                        version = outcome.chosen->version;
                        page = outcome.chosen->page;
                        if (classic) {
                            tool_install::tool tool{"muac-setup", "muac-setup.exe", release_source::file_url(repo, *outcome.chosen, "muac-setup.json")};
                            std::string failure;
                            const auto manifest = tool_install::fetch_manifest(tool, failure);
                            if (!manifest || manifest->api != 1 || manifest->version != version) {
                                ok = false; error = failure.empty() ? "The MUA Classic Fix package does not match the selected release." : failure;
                            } else if (!muac::runtime::newer_compatible("", version, manifest->min_launcher, launcher_update::running_version())) {
                                ok = false; error = "This MUA Classic Fix release needs Ultimate Legends " + manifest->min_launcher + " or newer.";
                            }
                            if (!ok) { version.clear(); page.clear(); }
                        }
                    }
                    from_cache = outcome.from_cache;
                    if (error.empty()) error = outcome.error;
                }

                std::lock_guard lock(mutex_);
                if (generation != generation_) return;
                auto& done = checks_[key];
                done.checking = false;
                done.checked = clock::now();
                done.failed = !ok || from_cache;
                done.from_cache = from_cache;
                done.error = error;
                if (ok)
                {
                    done.version = version;
                    done.page = page;
                }
                else if (repo == "ChronoRixun/muac-fix") { done.version.clear(); done.page.clear(); }
            }).detach();
        }
    }

    void channel_changed()
    {
        std::lock_guard lock(mutex_);
        ++generation_;
        checks_.clear();
    }

    std::optional<std::string> installed_version(const std::filesystem::path& file)
    {
        std::error_code error;
        if (!std::filesystem::is_regular_file(file, error))
        {
            return std::nullopt;
        }

        const auto data = version_info(file);
        VS_FIXEDFILEINFO* info = nullptr;
        UINT length = 0;
        if (data.empty() ||
            !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info || length < sizeof(VS_FIXEDFILEINFO))
        {
            return std::string{};
        }

        const auto major = HIWORD(info->dwFileVersionMS);
        const auto minor = LOWORD(info->dwFileVersionMS);
        const auto patch = HIWORD(info->dwFileVersionLS);
        const auto build = LOWORD(info->dwFileVersionLS);
        return build ? std::format("{}.{}.{}.{}", major, minor, patch, build) : std::format("{}.{}.{}", major, minor, patch);
    }

    std::optional<std::string> xml2_fix_release_version(const std::filesystem::path& file)
    {
        const auto data = version_info(file);
        wchar_t* version = nullptr;
        UINT length = 0;
        // XML2 Fix's resource strings are US English / Unicode.
        if (data.empty() || !VerQueryValueW(data.data(), L"\\StringFileInfo\\040904b0\\Xml2FixReleaseVersion",
                                          reinterpret_cast<void**>(&version), &length) || !version || length < 2)
            return std::nullopt;
        return utils::string::convert(std::wstring(version, length - 1));
    }

    std::optional<std::string> muac_installed_version(const std::filesystem::path& folder)
    {
        // Setup has recorded the whole release (including a prerelease suffix)
        // since 0.2.0. A manually prepared installation may have only VERSIONINFO.
        if (muac::runtime::recovery_pending(folder)) return std::string{};
        const auto resource = installed_version(folder / "dinput8.dll");
        if (!resource) return resource;
        try {
            const auto json = muac::runtime::read_status_file(folder / "_muac/runtime.json", 128 * 1024);
            const auto hash = utils::cryptography::sha256::compute(muac::runtime::read_status_file(folder / "dinput8.dll", 64 * 1024 * 1024), true);
            if (const auto version = muac::runtime::record_version(json, hash)) return version;
        } catch (const std::exception&) { /* Older/manual installs use the DLL resource. */ }
        return resource;
    }

    void write_status(const game_config::game_config_t& config, rapidjson::Value& out, rapidjson::Document::AllocatorType& allocator)
    {
        out.SetNull();
        if (config.patch_file.empty())
        {
            return;
        }

        // The release the launcher installed (a beta reads as its numeric resource otherwise).
        std::optional<std::string> installed;
        if (const auto folder = config.get_install_path(); folder && !folder->empty())
        {
            installed = config.game_key == "muac" ? muac_installed_version(*folder) : patch_channel::installed_version(config, *folder);
        }

        // Only a patch with a repository follows the update channel (the XML2 Fix); a Debug build's stand-in
        // release (patch-release) is read as before.
        const auto follows = !config.patch_repo.empty() &&
                             config.patch_release_url == "https://api.github.com/repos/" + config.patch_repo + "/releases/latest";
        const auto channel = follows ? release_source::current_channel() : release_channel::channel::stable;
        const auto beta = channel == release_channel::channel::beta;
        std::string latest;
        std::string page;
        std::string error;
        auto checking = false;
        auto from_cache = false;
        if (!config.patch_release_url.empty() && !utils::flags::has_flag("offline"))
        {
            const auto key = follows ? config.patch_repo + "|" + release_channel::channel_name(channel) : config.patch_release_url;
            std::lock_guard lock(mutex_);
            auto& check = checks_[key];
            check_if_stale(key, config.patch_release_url, follows ? config.patch_repo : std::string{}, channel, check);
            latest = check.version;
            page = check.page;
            checking = check.checking;
            from_cache = check.from_cache;
            error = check.error;
        }

        // A patch file without a version resource isn't one the launcher can date: it is replaced
        // at the next launch anyway, so any release counts as newer.
        const auto folder = config.game_key == "muac" ? config.get_install_path() : std::nullopt;
        const bool migration = folder && muac::runtime::needs_wine_migration(*folder);
        if (config.game_key == "muac" && muac::platform::is_wine() && !latest.empty() && release_channel::compare(latest, "0.2.2") < 0) {
            latest.clear();
            error = "MUA 2006 on Proton needs MUA Classic Fix 0.2.2 or newer on your selected update channel.";
        }
        const auto update_available = installed && !latest.empty() &&
            (config.game_key == "muac" ? muac::runtime::newer_compatible(*installed, latest, "", "", migration) :
             (installed->empty() || tool_install::compare_versions(latest, *installed) > 0));

        out.SetObject();
        out.AddMember("installed", installed ? make_string(*installed, allocator) : rapidjson::Value(rapidjson::kNullType), allocator);
        out.AddMember("latest", latest.empty() ? rapidjson::Value(rapidjson::kNullType) : make_string(latest, allocator), allocator);
        out.AddMember("page", make_string(page, allocator), allocator);
        out.AddMember("checking", checking, allocator);
        out.AddMember("updateAvailable", update_available, allocator);
        out.AddMember("wineMigration", migration && installed && *installed == latest, allocator);
        // The update channel: "beta" only for a patch that follows it; a pre-release in the folder
        // (the page's Beta badge); on Stable, a beta newer than the latest release (it stays until
        // the player switches back, Settings > Update channel); the channel's last release found when
        // GitHub couldn't be asked (fromCache), and why GitHub couldn't be asked (error).
        out.AddMember("channel", rapidjson::StringRef(release_channel::channel_name(channel)), allocator);
        out.AddMember("prerelease", installed && release_channel::is_prerelease(*installed), allocator);
        out.AddMember("aheadOfStable", !beta && installed && release_channel::is_ahead_of(*installed, latest), allocator);
        out.AddMember("fromCache", from_cache, allocator);
        out.AddMember("error", make_string(error, allocator), allocator);
    }
}
