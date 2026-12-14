//
// Created by laojk on 2025-11-27.
//

#include "Stream-Fetch/FetchManager.h"

#include <filesystem>
#include <map>
#include <sstream>
#include <regex>
#include <ctime>
#include <chrono>
#include <iomanip>
#include <thread>
#include <sys/wait.h>

#include <nlohmann/json.hpp>
#include <cpr/cpr.h>

#include "spdlog/spdlog.h"

namespace {
    std::string formatViewCount(long long count) {
        if (count >= 1000000000) {
            return std::to_string(count / 1000000000) + "." + std::to_string((count % 1000000000) / 100000000) + "B";
        } else if (count >= 1000000) {
            return std::to_string(count / 1000000) + "." + std::to_string((count % 1000000) / 100000) + "M";
        } else if (count >= 1000) {
            return std::to_string(count / 1000) + "." + std::to_string((count % 1000) / 100) + "K";
        }
        return std::to_string(count);
    }

    std::string formatDuration(int seconds) {
        int hours = seconds / 3600;
        int minutes = (seconds % 3600) / 60;
        int secs = seconds % 60;
        if (hours > 0) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", hours, minutes, secs);
            return std::string(buf);
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%d:%02d", minutes, secs);
        return std::string(buf);
    }

    std::string formatDate(time_t timestamp) {
        if (timestamp == 0) return "unknown";
        std::tm* tm = std::localtime(&timestamp);
        char buffer[32];
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", tm);
        return std::string(buffer);
    }

    time_t parseYoutubeUploadDate(const std::string& video_id) {
        try {
            auto response = cpr::Get(cpr::Url{"https://www.youtube.com/watch?v=" + video_id},
                cpr::Header{{"User-Agent", "Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)"}},
                cpr::Timeout{10000});
            if (response.status_code == 200) {
                std::regex date_regex("\"uploadDate\"\\s*:\\s*\"([^\"]+)\"");
                std::smatch match;
                if (std::regex_search(response.text, match, date_regex)) {
                    std::string date_str = match[1].str();
                    std::tm tm = {};
                    std::istringstream ss(date_str);
                    ss >> std::get_time(&tm, "%Y-%m-%d");
                    if (!ss.fail()) {
                        return std::mktime(&tm);
                    }
                }
            }
        } catch (const std::exception& e) {
            spdlog::debug("Failed to get upload date for {}: {}", video_id, e.what());
        }
        return 0;
    }

    std::string htmlUnescape(const std::string& input) {
        std::string result = input;
        std::regex em_tag("<em class=\"keyword\">(.*?)</em>");
        result = std::regex_replace(result, em_tag, "$1");
        result = std::regex_replace(result, std::regex("&amp;"), "&");
        result = std::regex_replace(result, std::regex("&lt;"), "<");
        result = std::regex_replace(result, std::regex("&gt;"), ">");
        result = std::regex_replace(result, std::regex("&quot;"), "\"");
        return result;
    }
}

namespace StreamFetch {
    #if defined(_DEBUG) || defined(DEBUG) || !defined(NDEBUG)
    #define GLOBAL_WORKING_DIR "../testdata/"
    #define GLOBAL_CONFIG_PATH "../testdata/config.json"
    #else
    #define GLOBAL_WORKING_DIR "./data/"
    #define GLOBAL_CONFIG_PATH "config.json"
    #endif

    static std::map<int, std::string> error_code_and_msg = {
            {-1, "url not valid"},
            {-2, "authentication failed"},
            {-3, "video not found"},
            {-4, "network error"},
            {-100, "unknown error"}
    };

    FetchManager::FetchManager(const std::string& base, std::size_t limit)
        : baseSavePath(std::move(base)), storageLimitMB(limit) {
        // create base path if not exists
        std::filesystem::create_directories(baseSavePath);
        // make sure base path ends with /
        if (baseSavePath.back() != '/' && baseSavePath.back() != '\\') {
            baseSavePath += '/';
        }
    }

    FetchManager::StreamFetchResult FetchManager::fetchFromURL(const std::string &url) const {
        // check if url is valid
        if (url.find("bilibili") != std::string::npos || url.find("b23.tv") != std::string::npos) {
            // parse vid and sub_index from url
            std::string vid;
            int sub_index = 1;          // starts from 1 not 0
            size_t pos = url.find("video/");
            if (pos == std::string::npos) {
                cpr::Response r = cpr::Head(cpr::Url{url}, cpr::Timeout{10000});
                std::string distinct_url = r.url.str();
                if (distinct_url != url && distinct_url.find("video/") != std::string::npos) {
                  return fetchFromURL(distinct_url);
                }
                spdlog::info("bilibili url invalid {}", url);
            } else {
                size_t start = pos + 6;
                size_t end = url.find_first_of("/?", start);
                vid = url.substr(start, end - start);
                // check for sub_index
                pos = url.find("p=");
                if (pos != std::string::npos) {
                    size_t start_p = pos + 2;
                    size_t end_p = url.find_first_of("&", start_p);
                    try {
                        sub_index = std::stoi(url.substr(start_p, end_p - start_p));
                    } catch (const std::exception &) {
                        sub_index = 1;
                    }
                }
                return saveBilibiliVideo(vid, sub_index);
            }
        } else if (url.find("youtube") != std::string::npos || url.find("youtu.be") != std::string::npos) {
            size_t pos = url.find("v=");
            if (pos == std::string::npos) {
                cpr::Response r = cpr::Head(cpr::Url{url}, cpr::Timeout{10000});
                std::string distinct_url = r.url.str();
                if (distinct_url != url && distinct_url.find("v=") != std::string::npos) {
                    return fetchFromURL(distinct_url);
                }
                spdlog::info("youtube url invalid {}", url);
            } else {
                auto start = pos + 2;
                auto end = url.find_first_of("&?", start);
                std::string vid = url.substr(start, end - start);
                return saveYoutubeVideo(vid);
            }
        } else {
            spdlog::info("unsupported url {}", url);
        }
        return {-1, error_code_and_msg[-1]};
    }

    // private methods
    FetchManager::StreamFetchResult FetchManager::saveYoutubeVideo(const std::string &vid) const {
        auto download_url = "https://www.youtube.com/watch?v=" + vid;
        auto full_save_path = baseSavePath + "ytb-" + vid + ".m4a";

        auto savePathReal = collectAndCache(full_save_path, VideoPlatform::YOUTUBE, download_url);
        if (!savePathReal.has_value()) {
            return {-4, error_code_and_msg[-4]};
        }

        std::string title = vid;
        int duration = 0;
        std::filesystem::path jsonPath = std::filesystem::path(savePathReal.value()).replace_extension(".m4a.info.json");
        if (std::filesystem::exists(jsonPath)) {
            try {
                std::ifstream i(jsonPath);
                nlohmann::json j;
                i >> j;
                if (j.contains("title")) {
                    title = j["title"].get<std::string>();
                }
                if (j.contains("duration")) {
                    duration = j["duration"].get<int>();
                }
            } catch (const std::exception& e) {
                spdlog::warn("Failed to parse YouTube metadata json: {}", e.what());
            }
        }

        return {0, "success", title, duration, savePathReal.value(), vid, ""};
    }

    FetchManager::StreamFetchResult FetchManager::saveBilibiliVideo(const std::string &vid, int sub_index) const {
        // if vid begins with "BV", use bvid parameter, else use aid parameter
        cpr::Response r = cpr::Get(cpr::Url{"https://api.bilibili.com/x/web-interface/wbi/view"},
            cpr::Parameters{vid.rfind("BV", 0) == 0 ? cpr::Parameter{"bvid", vid} : cpr::Parameter{"aid", vid}},
            cpr::Timeout{15000});
        if (r.status_code != 200) {
            return {-4, error_code_and_msg[-4]};
        }
        std::string bvid;
        std::string title;
        long long cid = 0;
        int duration = 0;
        try {
            auto j = nlohmann::json::parse(r.text);
            if (j.value("code", -100) != 0 || !j.contains("data")) {
                return {-3, error_code_and_msg[-3]};
            }
            auto &data = j["data"];
            bvid = data.value("bvid", std::string());
            title = data.value("title", std::string());
            if (data.contains("pages") && data["pages"].is_array()) {
                bool found = false;
                for (const auto &p : data["pages"]) {
                    if (p.value("page", 0) == sub_index) {
                        cid = p.value("cid", 0LL);
                        duration = p.value("duration", 0);
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    // fallback: treat sub_index as one-based index
                    if (sub_index > 0 && sub_index <= static_cast<int>(data["pages"].size())) {
                        const auto &p = data["pages"][sub_index-1];
                        cid = p.value("cid", 0LL);
                        duration = p.value("duration", 0);
                    }
                }
            }
        } catch (const std::exception &) {
            return {-100, error_code_and_msg[-100]};
        }

        if (cid == 0) {
            return {-3, error_code_and_msg[-3]};
        }

        // get downloading url
        r = cpr::Get(cpr::Url{"https://api.bilibili.com/x/player/playurl"},
            cpr::Parameters{cpr::Parameter{"bvid", bvid},
                               cpr::Parameter{"cid", std::to_string(cid)},
                               cpr::Parameter{"qn", "32"},
                               cpr::Parameter{"fnval", "16"}},
            cpr::Timeout{15000});
        if (r.status_code != 200) {
            return {-4, error_code_and_msg[-4]};
        }
        // baseUrl first, then backupUrl mirrors; some mirrors (e.g. akamaized.net) reject us outright
        std::vector<std::string> audio_links;
        try {
            auto j = nlohmann::json::parse(r.text);
            if (j.value("code", -100) != 0 || !j["data"]["dash"].contains("audio")) {
                return {-3, error_code_and_msg[-3]};
            }
            auto &audio = j["data"]["dash"]["audio"];
            if (!audio.is_array() || audio.empty()) {
                return {-3, error_code_and_msg[-3]};
            }
            auto base_url = audio[0].value("baseUrl", std::string());
            if (!base_url.empty()) {
                audio_links.push_back(base_url);
            }
            if (audio[0].contains("backupUrl") && audio[0]["backupUrl"].is_array()) {
                for (const auto &u : audio[0]["backupUrl"]) {
                    if (u.is_string()) {
                        audio_links.push_back(u.get<std::string>());
                    }
                }
            }
        } catch (const std::exception &) {
            return {-100, error_code_and_msg[-100]};
        }
        if (audio_links.empty()) {
            return {-3, error_code_and_msg[-3]};
        }

        // download audio
        std::string savePath = baseSavePath + "bilibili_" + bvid + "_" + std::to_string(cid) + ".m4s";
        for (const auto &audio_link : audio_links) {
            auto savePathReal = collectAndCache(savePath, VideoPlatform::BILIBILI, audio_link);
            if (savePathReal.has_value()) {
                return {0, "success", title, duration, savePathReal.value(), bvid, std::to_string(cid)};
            }
        }
        return {-4, error_code_and_msg[-4]};
    }

    std::optional<std::string> FetchManager::collectAndCache(const std::string &filename,
                                    FetchManager::VideoPlatform platform, const std::string &url) {
        // find if file already exists
        auto pcm_path = filename.substr(0, filename.find_last_of('.')) + ".pcm";
        if (std::filesystem::exists(pcm_path)) {
            spdlog::info("cache hit for file {}", pcm_path);
            return pcm_path;
        }
        if (std::filesystem::exists(filename)) {
            spdlog::info("cache hit for file {}", filename);
            return convertM4S2PCM(filename);
        }

        switch (platform) {
            case VideoPlatform::BILIBILI: {
                auto fout = std::ofstream(filename, std::ios::binary);
                if (!fout) {
                    return {};
                }
                cpr::Response download_response = cpr::Get(cpr::Url{url},
                    cpr::Header{
                        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36"
                                       " (KHTML, like Gecko) Chrome/91.0.4472.124 Safari/537.36"},
                        {"Referer", "https://www.bilibili.com/"},
                        // The bilivideo.com CDN rejects non-range requests with HTTP 567.
                        {"Range", "bytes=0-"},
                    },
                    cpr::WriteCallback(
                        [&fout](std::string_view data, intptr_t _) {
                            fout.write(data.data(), data.size());
                            return true;
                    }),
                    // Generous ceiling: long audio tracks legitimately take a
                    // while, but a stuck CDN must not hang us forever.
                    cpr::Timeout{180000},
                    // Stall guard: fewer than 1 KB/s for 30s -> bail out.
                    cpr::LowSpeed{1024, std::chrono::seconds{30}});
                if (download_response.error.code == cpr::ErrorCode::OPERATION_TIMEDOUT) {
                    spdlog::warn("Bilibili audio download stalled/timed out for {}", url);
                    fout.close();
                    std::filesystem::remove(filename);
                    return {};
                }
                // check status code
                if (download_response.status_code != 200 && download_response.status_code != 206) {
                    spdlog::warn("Bilibili audio download failed with status {} for {}",
                        download_response.status_code, url);
                    fout.close();
                    std::filesystem::remove(filename);
                    return {};
                }
                // check file size
                if (download_response.header.find("Content-Length") != download_response.header.end()) {
                    size_t content_length = std::stoull(download_response.header.at("Content-Length"));
                    fout.flush();
                    auto file_size = std::filesystem::file_size(filename);
                    if (file_size != content_length) {
                        spdlog::error("downloaded file size mismatch: expected {}, got {}",
                            content_length, file_size);
                        fout.close();
                        std::filesystem::remove(filename);
                        return {};
                    }
                }
                fout.close();
                return convertM4S2PCM(filename);
            }
            case VideoPlatform::YOUTUBE: {
                // constructing command for yt-dlp
                // timeout 30s bin/yt-dlp_linux [url] -o [baseSavePath/filename] -x --audio-format m4a --audio-quality 0 --write-info-json
                std::filesystem::path fpath(filename);
                std::string cmd = "timeout 30s ./bin/yt-dlp_linux \"" + url + "\" -P \"" +
                    fpath.parent_path().string() + "\" -o \"" + fpath.filename().string() +
                    "\" -x --audio-format m4a --audio-quality 0 --write-info-json --cookies " + GLOBAL_WORKING_DIR + "cookies.txt";

                spdlog::debug("executing yt-dlp command: {}", cmd);

                #if defined(_DEBUG) || defined(DEBUG) || !defined(NDEBUG)
                #else
                cmd = cmd + " > /dev/null 2>&1";
                #endif
                int ret = std::system(cmd.c_str());

                if (ret != 0) {
                    spdlog::error("yt-dlp failed with exit code: {}", ret);
                    return {};
                }

                // Check if the expected file exists (filename is passed as "ytb-VID.m4a", need full path)
                if (!std::filesystem::exists(filename)) {
                    spdlog::error("yt-dlp finished but file not found: {}", filename);
                    return {};
                }
                return convertM4S2PCM(filename);
            }
            default: {
                return {};
            }
        }
    }

    std::optional<std::string> FetchManager::convertM4S2PCM(const std::string &path) {
        if (!std::filesystem::exists(path)) {
            spdlog::error("input file does not exist: {}", path);
            return {};
        }

        std::string output_path = path.substr(0, path.find_last_of('.')) + ".pcm";

        // Use FFmpeg to convert m4s to 16-bit stereo 48kHz PCM.
        // Wrap with `timeout 60s` so a wedged ffmpeg can't hang the fetch
        // pipeline forever — observed in the wild on malformed DASH/m4s
        // segments where the download completes but conversion never returns.
        // todo: make sure ffmpeg is installed and in PATH or just use ffmpeg static build
        std::string ffmpeg_cmd = "timeout 20s ffmpeg -nostdin -i \"" + path + "\" -quality good -c:a pcm_s16le -f s16le -ar 48000 -ac 2 \"" + output_path + "\" -y";

        std::string ffmpeg_cmd_silent = ffmpeg_cmd + " > /dev/null 2>&1";
        int ret = std::system(ffmpeg_cmd_silent.c_str());
        if (ret != 0) {
            // `timeout` returns 124 when it kills the child; surface that
            // specifically so the log line is actionable rather than the
            // opaque "exit code: 31744" you'd otherwise see.
            int exit_status = WIFEXITED(ret) ? WEXITSTATUS(ret) : -1;
            if (exit_status == 124) {
                spdlog::error("ffmpeg conversion timed out after 60s on {}", path);
            } else {
                spdlog::error("ffmpeg conversion failed with exit code: {}", ret);
            }
            std::error_code ec;
            std::filesystem::remove(output_path, ec);
            return {};
        }

        if (!std::filesystem::exists(output_path)) {
            spdlog::error("output pcm file was not created: {}", output_path);
            return {};
        }

        spdlog::info("successfully converted {} to PCM", path);
        return output_path;
    }

    std::vector<FetchManager::SearchResult> FetchManager::searchBilibili(const std::string& keyword, int max_results) const {
        std::vector<SearchResult> results;
        auto doSearch = [this, &results, &keyword, max_results]() -> bool {
            auto response = cpr::Get(
                cpr::Url{"https://api.bilibili.com/x/web-interface/search/type"},
                cpr::Header{
                    // {"Cookie", "buvid3=" + buvid},   // buvid3 may not be necessary, you can retry for few times
                    {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
                    {"Referer", "https://www.bilibili.com/"}
                },
                cpr::Parameters{
                    {"search_type", "video"},
                    {"keyword", keyword},
                    {"page", "1"},
                    {"page_size", std::to_string(max_results)}
                },
                cpr::Timeout{30000}
            );
            if (response.error.code == cpr::ErrorCode::OPERATION_TIMEDOUT) {
                spdlog::warn("Bilibili search timed out after 30s");
                return true;
            }
            if (response.status_code == 412) {
                return false;
            }
            if (response.status_code != 200) {
                spdlog::warn("Bilibili search failed with status: {}", response.status_code);
                return true;
            }
            auto j = nlohmann::json::parse(response.text);
            if (j.value("code", -1) != 0) {
                if (j.value("code", -1) == -412) {
                    return false;
                }
                spdlog::warn("Bilibili search API error: {}", j.value("message", "unknown"));
                return true;
            }
            if (!j.contains("data") || !j["data"].contains("result")) {
                return true;
            }
            for (const auto& v : j["data"]["result"]) {
                if (results.size() >= static_cast<size_t>(max_results)) break;
                SearchResult r;
                r.platform = "bilibili";
                r.title = htmlUnescape(v.value("title", ""));
                r.creator = v.value("author", "");
                r.duration = v.value("duration", "");
                r.view_count = formatViewCount(v.value("play", 0LL));
                r.publish_date = formatDate(v.value("pubdate", 0));
                r.url = "https://www.bilibili.com/video/" + v.value("bvid", "");
                r.bvid_or_vid = v.value("bvid", "");
                results.push_back(r);
            }
            return true;
        };

        try {
            int search_count = 0;
            while (!doSearch()) {
                search_count++;
                if (search_count >= maxRetryTimeBiliSearch) {
                    spdlog::warn("Bilibili search repeatedly hit anti-crawling measures, aborting search");
                    break;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            spdlog::debug("Bilibili search completed with {} results", results.size());
        } catch (const std::exception& e) {
            spdlog::error("Exception in Bilibili search: {}", e.what());
        }
        return results;
    }

    std::vector<FetchManager::SearchResult> FetchManager::searchYoutube(const std::string& keyword, int max_results) const {
        std::vector<SearchResult> results;
        try {
            std::string cmd = "timeout 30s ./bin/yt-dlp_linux \"ytsearch" + 
                              std::to_string(max_results) + ":" + keyword + 
                              "\" --dump-json --flat-playlist --cookies " + GLOBAL_WORKING_DIR + "cookies.txt 2>/dev/null";
            
            spdlog::debug("Executing YouTube search: {}", cmd);
            
            FILE* pipe = popen(cmd.c_str(), "r");
            if (!pipe) {
                spdlog::error("Failed to execute yt-dlp search");
                return results;
            }
            char buffer[4096];
            std::string output;
            while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
                output += buffer;
            }
            pclose(pipe);
            
            std::istringstream stream(output);
            std::string line;
            while (std::getline(stream, line) && results.size() < static_cast<size_t>(max_results)) {
                try {
                    auto j = nlohmann::json::parse(line);
                    SearchResult r;
                    r.platform = "youtube";
                    r.title = j.value("title", "");
                    r.creator = j.value("channel", "");
                    int duration = 0;
                    if (!j["duration"].is_null()) {
                        duration = j.value("duration", 0);
                    }
                    r.duration = formatDuration(duration);
                    long long views = 0;
                    if (!j["view_count"].is_null()) {
                        views = j.value("view_count", 0LL);
                    }
                    r.view_count = formatViewCount(views);
                    r.url = j.value("webpage_url", "");
                    r.bvid_or_vid = j.value("id", "");
                    r.publish_date = formatDate(parseYoutubeUploadDate(r.bvid_or_vid));
                    results.push_back(r);
                } catch (const std::exception& e) {
                    spdlog::debug("Failed to parse YouTube search result: {}", e.what());
                }
            }
        } catch (const std::exception& e) {
            spdlog::error("Exception in YouTube search: {}", e.what());
        }
        return results;
    }

    std::vector<FetchManager::SearchResult> FetchManager::search(const std::string& keyword, int max_results) {
        std::vector<SearchResult> yt_results;
        std::vector<SearchResult> bili_results;

        std::thread yt_thread([this, &keyword, max_results, &yt_results]() {
            yt_results = searchYoutube(keyword, max_results);
        });
        std::thread bili_thread([this, &keyword, max_results, &bili_results]() {
            bili_results = searchBilibili(keyword, max_results);
        });

        yt_thread.join();
        bili_thread.join();
        
        std::vector<SearchResult> combined;
        combined.reserve(yt_results.size() + bili_results.size());
        combined.insert(combined.end(), yt_results.begin(), yt_results.end());
        combined.insert(combined.end(), bili_results.begin(), bili_results.end());
        spdlog::debug("Search completed with {} YouTube results and {} Bilibili results", yt_results.size(), bili_results.size());
        return combined;
    }

    std::vector<FetchManager::SearchResult> FetchManager::searchByPlatform(const std::string& keyword, const std::string& platform, int max_results) {
        if (platform == "youtube") {
            return searchYoutube(keyword, max_results);
        } else {
            return searchBilibili(keyword, max_results);
        }
    }

} // StreamFetch