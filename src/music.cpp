#include <Geode/Geode.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/binding/Slider.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/loader/Event.hpp>
#include <cctype>
#include <fmod.hpp>
#include <algorithm>
#include <chrono>

using namespace geode::prelude;

static std::chrono::steady_clock::time_point g_lastReuploadAt;
static bool g_reuploadCooldownActive = false;

struct Track {
    std::string title;
    std::string artist;
    std::string sourceUrl;   // spotify track url or youtube url
    std::string downloadUrl; // cached resolved download url
    std::string provider;    // "spotify" or "youtube"
    int duration = 0;        // seconds
};

static std::string trimStr(std::string q) {
    while (!q.empty() && (q.front()==' '||q.front()=='\n'||q.front()=='\r'||q.front()=='\t')) q.erase(q.begin());
    while (!q.empty() && (q.back()==' '||q.back()=='\n'||q.back()=='\r'||q.back()=='\t')) q.pop_back();
    return q;
}
static std::string jsonEscape(std::string s) {
    std::string o; o.reserve(s.size()+8);
    for (char c : s) {
        switch (c) {
            case '\\': o += "\\\\"; break;
            case '"': o += "\\\""; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default: if ((unsigned char)c >= 32) o += c; break;
        }
    }
    return o;
}
static std::string jsonUnescape(std::string const& s) {
    std::string o; o.reserve(s.size());
    for (size_t i=0;i<s.size();++i) {
        if (s[i]=='\\' && i+1<s.size()) {
            char n=s[++i];
            if(n=='n') o+='\n'; else if(n=='r') o+='\r'; else if(n=='t') o+='\t'; else if(n=='"'||n=='\\') o+=n; else {o+='\\'; o+=n;}
        } else o+=s[i];
    }
    return o;
}
static std::string extractJsonString(std::string const& src, std::string const& key, size_t start=0) {
    auto p = src.find("\""+key+"\"", start);
    if (p==std::string::npos) return "";
    p = src.find(':', p);
    if (p==std::string::npos) return "";
    ++p;
    while (p<src.size() && (src[p]==' '||src[p]=='\t'||src[p]=='\r'||src[p]=='\n')) ++p;
    if (p>=src.size() || src[p]!='"') return "";
    ++p; std::string out;
    for (; p<src.size(); ++p) {
        if (src[p]=='\\' && p+1<src.size()) { out+=src[p]; out+=src[p+1]; ++p; continue; }
        if (src[p]=='"') break;
        out+=src[p];
    }
    return jsonUnescape(out);
}
static int extractJsonInt(std::string const& src, std::string const& key, size_t start=0) {
    auto p = src.find("\""+key+"\"", start);
    if (p==std::string::npos) return 0;
    p = src.find(':', p); if (p==std::string::npos) return 0; ++p;
    while (p<src.size() && (src[p]==' '||src[p]=='\t'||src[p]=='\r'||src[p]=='\n')) ++p;
    size_t e=p; if (e<src.size() && (src[e]=='-')) ++e;
    while (e<src.size() && isdigit((unsigned char)src[e])) ++e;
    if (e>p) { try { return std::stoi(src.substr(p,e-p)); } catch(...) {} }
    return 0;
}
static std::string urlEncode(std::string const& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o; o.reserve(s.size()*3);
    for (unsigned char c : s) {
        if (isalnum(c) || c=='-'||c=='_'||c=='.'||c=='~') o += (char)c;
        else { o += '%'; o += hex[c>>4]; o += hex[c&15]; }
    }
    return o;
}

class MusicManager {
public:
    static MusicManager& get() {
        static MusicManager inst;
        return inst;
    }

    std::vector<Track> playlist; // saved playlist
    std::vector<Track> results;  // search results in memory
    int currentIndex = -1;       // index in results
    bool playing = false;
    bool paused = false;
    float volume = 1.0f;
    float currentTime = 0.f;
    float totalTime = 0.f;
    std::string status = "Idle";
    std::string provider = "spotify"; // spotify | youtube
    async::TaskHolder<web::WebResponse> searchTask;
    async::TaskHolder<web::WebResponse> resolveTask;
    async::TaskHolder<web::WebResponse> downloadTask;
    std::string currentFilePath;

    FMOD::Sound* m_sound = nullptr;
    FMOD::Channel* m_channel = nullptr;

    std::filesystem::path playlistPath() {
        auto dir = dirs::getModsSaveDir();
        return std::filesystem::path(dir.string()) / "playlist.json";
    }
    std::filesystem::path cacheDir() {
        auto dir = dirs::getModRuntimeDir();
        return std::filesystem::path(dir.string()) / "music_cache";
    }

    void ensureCacheDir() {
        std::error_code ec;
        std::filesystem::create_directories(cacheDir(), ec);
    }

    void clearCache() {
        stopPlayback();
        std::error_code ec;
        auto d = cacheDir();
        if (std::filesystem::exists(d, ec)) {
            std::filesystem::remove_all(d, ec);
        }
        results.clear();
        currentIndex = -1;
        currentFilePath.clear();
    }

    void loadPlaylist() {
        playlist.clear();
        std::error_code ec;
        if (!std::filesystem::exists(playlistPath(), ec)) return;
        auto data = file::readString(playlistPath().string());
        if (!data) return;
        auto s = data.unwrap();
        size_t p = 0;
        while (true) {
            auto o = s.find('{', p);
            if (o == std::string::npos) break;
            auto e = s.find('}', o);
            if (e == std::string::npos) break;
            auto block = s.substr(o, e-o+1);
            Track t;
            t.title = extractJsonString(block, "title");
            t.artist = extractJsonString(block, "artist");
            t.sourceUrl = extractJsonString(block, "sourceUrl");
            t.provider = extractJsonString(block, "provider");
            t.duration = extractJsonInt(block, "duration");
            if (!t.title.empty() || !t.sourceUrl.empty()) playlist.push_back(t);
            p = e + 1;
        }
    }

    void savePlaylist() {
        std::string out = "[\n";
        for (size_t i=0;i<playlist.size();++i) {
            auto& t = playlist[i];
            out += "  {";
            out += "\"title\":\""+jsonEscape(t.title)+"\",";
            out += "\"artist\":\""+jsonEscape(t.artist)+"\",";
            out += "\"sourceUrl\":\""+jsonEscape(t.sourceUrl)+"\",";
            out += "\"provider\":\""+jsonEscape(t.provider)+"\",";
            out += "\"duration\":"+std::to_string(t.duration)+"}";
            if (i+1<playlist.size()) out += ",";
            out += "\n";
        }
        out += "]\n";
        (void)file::writeString(playlistPath().string(), out);
    }

    void cleanupSound() {
        if (m_channel) { m_channel->stop(); m_channel = nullptr; }
        if (m_sound) { m_sound->release(); m_sound = nullptr; }
    }

    bool playFile(std::string const& path) {
        auto* eng = FMODAudioEngine::sharedEngine();
        if (!eng || !eng->m_system) { status = "Audio system unavailable."; return false; }
        cleanupSound();
        auto result = eng->m_system->createSound(path.c_str(), FMOD_DEFAULT | FMOD_CREATESAMPLE, nullptr, &m_sound);
        if (result != FMOD_OK || !m_sound) {
            result = eng->m_system->createStream(path.c_str(), FMOD_DEFAULT, nullptr, &m_sound);
        }
        if (result != FMOD_OK || !m_sound) { status = "FMOD failed to load audio."; return false; }
        result = eng->m_system->playSound(m_sound, nullptr, false, &m_channel);
        if (result != FMOD_OK || !m_channel) { status = "FMOD failed to play audio."; cleanupSound(); return false; }
        m_channel->setVolume(volume);
        playing = true; paused = false; currentTime = 0.f; status = "Playing";
        return true;
    }

    void pause() { if (m_channel) m_channel->setPaused(true); paused = true; status = "Paused"; }
    void resume() { if (m_channel) m_channel->setPaused(false); paused = false; status = "Playing"; }
    void stopPlayback() { cleanupSound(); playing = false; paused = false; currentTime = 0.f; }
    void setVolume(float v) { volume = std::clamp(v, 0.f, 1.f); if (m_channel) m_channel->setVolume(volume); }
    void tick(float dt) {
        if (playing && !paused && m_channel) {
            bool isPlaying = false;
            m_channel->isPlaying(&isPlaying);
            if (isPlaying) {
                unsigned int pos = 0;
                m_channel->getPosition(&pos, FMOD_TIMEUNIT_MS);
                currentTime = (float)pos / 1000.f;
            } else {
                playing = false; paused = false; status = "Finished";
            }
        }
    }
};

class RGMusicPopup : public geode::Popup {
protected:
    TextInput* m_searchInput = nullptr;
    CCLabelBMFont* m_statusLabel = nullptr;
    CCLabelBMFont* m_nowLabel = nullptr;
    CCLabelBMFont* m_timeLabel = nullptr;
    CCLabelBMFont* m_sourceLabel = nullptr;
    Slider* m_volumeSlider = nullptr;

    bool setup() {
        this->setTitle("Listening Music");
        auto& mgr = MusicManager::get();
        mgr.loadPlaylist();
        mgr.ensureCacheDir();

        auto size = m_mainLayer->getContentSize();
        auto cx = size.width / 2.f;

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_mainLayer->addChild(menu);

        m_sourceLabel = CCLabelBMFont::create(("Source: " + mgr.provider).c_str(), "goldFont.fnt");
        m_sourceLabel->setScale(0.45f);
        m_sourceLabel->setPosition({cx, size.height - 28.f});
        m_sourceLabel->setColor(mgr.provider == "youtube" ? ccColor3B{255,80,80} : ccColor3B{80,255,120});
        m_mainLayer->addChild(m_sourceLabel);

        m_searchInput = TextInput::create(260.f, "Search song...");
        m_searchInput->setPosition({cx - 45.f, size.height - 55.f});
        m_mainLayer->addChild(m_searchInput);

        auto provSpr = ButtonSprite::create(mgr.provider == "youtube" ? "YouTube" : "Spotify", "goldFont.fnt", "GJ_button_05.png", .7f);
        auto provBtn = CCMenuItemSpriteExtra::create(provSpr, this, menu_selector(RGMusicPopup::onProvider));
        provBtn->setPosition({cx + 145.f, size.height - 55.f});
        provBtn->setID("rg-provider-btn"_spr);
        menu->addChild(provBtn);

        auto searchSpr = ButtonSprite::create("Search & Play", "goldFont.fnt", "GJ_button_01.png", .75f);
        auto searchBtn = CCMenuItemSpriteExtra::create(searchSpr, this, menu_selector(RGMusicPopup::onSearchPlay));
        searchBtn->setPosition({cx, size.height - 85.f});
        menu->addChild(searchBtn);

        m_nowLabel = CCLabelBMFont::create("Now listening: -", "bigFont.fnt");
        m_nowLabel->setScale(0.28f);
        m_nowLabel->setPosition({cx, size.height - 115.f});
        m_nowLabel->limitLabelWidth(size.width - 40.f, 0.28f, 0.1f);
        m_mainLayer->addChild(m_nowLabel);

        m_statusLabel = CCLabelBMFont::create(mgr.status.c_str(), "chatFont.fnt");
        m_statusLabel->setScale(0.55f);
        m_statusLabel->setPosition({cx, size.height - 132.f});
        m_statusLabel->setColor({180,180,180});
        m_statusLabel->limitLabelWidth(size.width - 40.f, 0.55f, 0.1f);
        m_mainLayer->addChild(m_statusLabel);

        auto prevSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        prevSpr->setScale(0.8f);
        auto prevBtn = CCMenuItemSpriteExtra::create(prevSpr, this, menu_selector(RGMusicPopup::onPrev));
        prevBtn->setPosition({cx - 90.f, 100.f});
        menu->addChild(prevBtn);

        auto pauseSpr = CCSprite::createWithSpriteFrameName("GJ_pauseBtn_001.png");
        pauseSpr->setScale(0.8f);
        auto pauseBtn = CCMenuItemSpriteExtra::create(pauseSpr, this, menu_selector(RGMusicPopup::onPlayPause));
        pauseBtn->setPosition({cx, 100.f});
        menu->addChild(pauseBtn);

        auto nextSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        nextSpr->setFlipX(true);
        nextSpr->setScale(0.8f);
        auto nextBtn = CCMenuItemSpriteExtra::create(nextSpr, this, menu_selector(RGMusicPopup::onNext));
        nextBtn->setPosition({cx + 90.f, 100.f});
        menu->addChild(nextBtn);

        m_timeLabel = CCLabelBMFont::create("00:00 / 00:00", "chatFont.fnt");
        m_timeLabel->setScale(0.7f);
        m_timeLabel->setPosition({cx, 72.f});
        m_mainLayer->addChild(m_timeLabel);

        auto volLbl = CCLabelBMFont::create("Volume", "chatFont.fnt");
        volLbl->setScale(0.5f);
        volLbl->setPosition({cx - 120.f, 48.f});
        m_mainLayer->addChild(volLbl);

        m_volumeSlider = Slider::create(this, menu_selector(RGMusicPopup::onVolume), 0.6f);
        m_volumeSlider->setPosition({cx + 20.f, 48.f});
        m_volumeSlider->setValue(mgr.volume);
        m_mainLayer->addChild(m_volumeSlider);

        auto saveSpr = ButtonSprite::create("Save Playlist", "goldFont.fnt", "GJ_button_04.png", .6f);
        auto saveBtn = CCMenuItemSpriteExtra::create(saveSpr, this, menu_selector(RGMusicPopup::onSaveCurrent));
        saveBtn->setPosition({cx - 80.f, 20.f});
        menu->addChild(saveBtn);

        auto plSpr = ButtonSprite::create("Play Playlist", "goldFont.fnt", "GJ_button_03.png", .6f);
        auto plBtn = CCMenuItemSpriteExtra::create(plSpr, this, menu_selector(RGMusicPopup::onPlayPlaylist));
        plBtn->setPosition({cx + 80.f, 20.f});
        menu->addChild(plBtn);

        this->schedule(schedule_selector(RGMusicPopup::onTick), 0.25f);
        this->refreshUI();
        return true;
    }

    void onProvider(CCObject* sender) {
        auto& mgr = MusicManager::get();
        mgr.provider = (mgr.provider == "spotify") ? "youtube" : "spotify";
        if (m_sourceLabel) {
            m_sourceLabel->setString(("Source: " + mgr.provider).c_str());
            m_sourceLabel->setColor(mgr.provider == "youtube" ? ccColor3B{255,80,80} : ccColor3B{80,255,120});
        }
        if (auto btn = static_cast<CCMenuItemSpriteExtra*>(sender)) {
            auto spr = ButtonSprite::create(mgr.provider == "youtube" ? "YouTube" : "Spotify", "goldFont.fnt", "GJ_button_05.png", .7f);
            btn->setNormalImage(spr);
        }
        mgr.status = "Provider: " + mgr.provider;
        this->refreshUI();
    }

    void onSearchPlay(CCObject*) {
        auto q = trimStr(m_searchInput->getString());
        if (q.empty()) return;
        auto& mgr = MusicManager::get();
        mgr.status = "Searching...";
        this->refreshUI();

        std::string url;
        if (mgr.provider == "youtube") {
            url = "https://spotify-youtube-search.wasmer.app/youtube?search=" + urlEncode(q);
        } else {
            url = "https://spotify-youtube-search.wasmer.app/spotify?search=" + urlEncode(q);
        }

        auto req = web::WebRequest();
        mgr.searchTask.spawn(req.get(url), [this](web::WebResponse res) {
            auto& mgr = MusicManager::get();
            if (!res.ok()) { mgr.status = "Search failed."; this->refreshUI(); return; }
            auto body = res.string().unwrapOr("");
            mgr.results.clear();

            if (mgr.provider == "youtube") {
                // parse youtube results
                size_t p = 0;
                while (true) {
                    auto pos = body.find("\"video_id\"", p);
                    if (pos == std::string::npos) break;
                    auto objStart = body.rfind('{', pos);
                    auto objEnd = body.find("}", pos);
                    if (objStart == std::string::npos || objEnd == std::string::npos) { p = pos + 1; break; }
                    // include a bit more to capture url/title/channel
                    auto nextObj = body.find("\"video_id\"", pos + 1);
                    auto blockEnd = (nextObj == std::string::npos ? body.rfind('}') : body.rfind('}', nextObj));
                    auto block = body.substr(objStart, (blockEnd > objStart ? blockEnd - objStart + 1 : 200));
                    Track t;
                    t.provider = "youtube";
                    t.title = extractJsonString(block, "title");
                    t.artist = extractJsonString(block, "channel");
                    t.sourceUrl = extractJsonString(block, "url");
                    // parse duration like "1:40"
                    auto durS = extractJsonString(block, "duration");
                    if (!durS.empty()) {
                        int mm=0, ss=0;
                        if (sscanf(durS.c_str(), "%d:%d", &mm, &ss) == 2) t.duration = mm*60+ss;
                    }
                    if (!t.sourceUrl.empty() && !t.title.empty()) mgr.results.push_back(t);
                    p = pos + 1;
                    if (mgr.results.size() >= 10) break;
                }
            } else {
                // parse spotify results
                size_t p = 0;
                while (true) {
                    auto pos = body.find("\"song_id\"", p);
                    if (pos == std::string::npos) break;
                    auto objStart = body.rfind('{', pos);
                    auto nextObj = body.find("\"song_id\"", pos + 1);
                    auto blockEnd = (nextObj == std::string::npos ? body.rfind('}') : body.rfind('}', nextObj));
                    if (objStart == std::string::npos || blockEnd == std::string::npos) { p = pos + 1; break; }
                    auto block = body.substr(objStart, blockEnd - objStart + 1);
                    Track t;
                    t.provider = "spotify";
                    t.title = extractJsonString(block, "track");
                    t.artist = extractJsonString(block, "artist");
                    t.sourceUrl = extractJsonString(block, "url");
                    int ms = extractJsonInt(block, "duration_ms");
                    if (ms > 0) t.duration = ms / 1000;
                    if (!t.sourceUrl.empty() && !t.title.empty()) mgr.results.push_back(t);
                    p = pos + 1;
                    if (mgr.results.size() >= 20) break;
                }
            }

            if (mgr.results.empty()) {
                mgr.status = "No results.";
                this->refreshUI();
                return;
            }
            mgr.currentIndex = 0;
            mgr.status = "Found " + std::to_string(mgr.results.size()) + " result(s). Playing first...";
            this->refreshUI();
            this->playCurrent();
        });
    }

    void playCurrent() {
        auto& mgr = MusicManager::get();
        if (mgr.currentIndex < 0 || mgr.currentIndex >= (int)mgr.results.size()) {
            mgr.status = "No track selected.";
            this->refreshUI();
            return;
        }
        auto t = mgr.results[mgr.currentIndex];
        mgr.status = "Resolving download...";
        this->refreshUI();

        if (t.provider == "youtube") {
            auto req = web::WebRequest();
            std::string url = "https://ccproject.serv00.net/ytdl2.php?url=" + urlEncode(t.sourceUrl);
            mgr.resolveTask.spawn(req.get(url), [this, t](web::WebResponse res) mutable {
                auto& mgr = MusicManager::get();
                if (!res.ok()) { mgr.status = "YouTube resolve failed."; this->refreshUI(); return; }
                auto body = res.string().unwrapOr("");
                auto dl = extractJsonString(body, "download");
                auto title = extractJsonString(body, "title");
                if (dl.empty()) { mgr.status = "No YouTube download URL."; this->refreshUI(); return; }
                t.downloadUrl = dl;
                if (!title.empty()) t.title = title;
                this->downloadAndPlay(t);
            });
        } else {
            // spotify: use spotify download api
            auto req = web::WebRequest();
            std::string url = "https://dl-apis-hutchingd.wasmer.app/api/d/spotify?url=" + urlEncode(t.sourceUrl);
            mgr.resolveTask.spawn(req.get(url), [this, t](web::WebResponse res) mutable {
                auto& mgr = MusicManager::get();
                if (!res.ok()) { mgr.status = "Spotify resolve failed."; this->refreshUI(); return; }
                auto body = res.string().unwrapOr("");
                if (body.find("\"success\":true") == std::string::npos && body.find("\"success\": true") == std::string::npos) {
                    mgr.status = "Spotify API error.";
                    this->refreshUI();
                    return;
                }
                auto dl = extractJsonString(body, "download_url");
                auto title = extractJsonString(body, "title");
                auto artist = extractJsonString(body, "artist");
                int duration = extractJsonInt(body, "duration");
                if (dl.empty()) { mgr.status = "No Spotify download URL."; this->refreshUI(); return; }
                t.downloadUrl = dl;
                if (!title.empty()) t.title = title;
                if (!artist.empty()) t.artist = artist;
                if (duration > 0) t.duration = duration;
                this->downloadAndPlay(t);
            });
        }
    }

    void downloadAndPlay(Track t) {
        auto& mgr = MusicManager::get();
        mgr.status = "Downloading audio...";
        this->refreshUI();
        auto req = web::WebRequest();
        mgr.downloadTask.spawn(req.get(t.downloadUrl), [this, t](web::WebResponse res) {
            auto& mgr = MusicManager::get();
            if (!res.ok()) { mgr.status = "Audio download failed."; this->refreshUI(); return; }
            auto data = res.data();
            mgr.ensureCacheDir();
            std::string ext = ".mp3";
            auto pathStr = (mgr.cacheDir() / ("track_" + std::to_string(mgr.currentIndex) + ".mp3")).string();
            auto ok = file::writeBinary(pathStr, data);
            if (!ok) { mgr.status = "Failed to save audio."; this->refreshUI(); return; }

            mgr.currentFilePath = pathStr;
            mgr.totalTime = (float)t.duration;
            // update stored result with resolved info
            if (mgr.currentIndex >= 0 && mgr.currentIndex < (int)mgr.results.size()) {
                mgr.results[mgr.currentIndex].title = t.title;
                mgr.results[mgr.currentIndex].artist = t.artist;
                mgr.results[mgr.currentIndex].duration = t.duration;
                mgr.results[mgr.currentIndex].downloadUrl = t.downloadUrl;
            }

            if (!mgr.playFile(mgr.currentFilePath)) {
                this->refreshUI();
                return;
            }
            this->refreshUI();
        });
    }

    void onPlayPause(CCObject*) {
        auto& mgr = MusicManager::get();
        if (mgr.currentFilePath.empty()) {
            if (mgr.currentIndex >= 0 && mgr.currentIndex < (int)mgr.results.size()) this->playCurrent();
            else { mgr.status = "No track loaded."; this->refreshUI(); }
            return;
        }
        if (!mgr.playing && !mgr.paused) {
            mgr.playFile(mgr.currentFilePath);
        } else if (mgr.paused) {
            mgr.resume();
        } else {
            mgr.pause();
        }
        this->refreshUI();
    }

    void onNext(CCObject*) {
        auto& mgr = MusicManager::get();
        if (mgr.results.empty()) { mgr.status = "No search results."; this->refreshUI(); return; }
        mgr.currentIndex = (mgr.currentIndex + 1) % (int)mgr.results.size();
        mgr.status = "Next...";
        this->refreshUI();
        this->playCurrent();
    }

    void onPrev(CCObject*) {
        auto& mgr = MusicManager::get();
        if (mgr.results.empty()) { mgr.status = "No search results."; this->refreshUI(); return; }
        if (mgr.currentIndex <= 0) mgr.currentIndex = (int)mgr.results.size() - 1;
        else mgr.currentIndex--;
        mgr.status = "Previous...";
        this->refreshUI();
        this->playCurrent();
    }

    void onVolume(CCObject*) {
        auto& mgr = MusicManager::get();
        if (m_volumeSlider) mgr.setVolume(m_volumeSlider->getValue());
    }

    void onSaveCurrent(CCObject*) {
        auto& mgr = MusicManager::get();
        if (mgr.currentIndex < 0 || mgr.currentIndex >= (int)mgr.results.size()) {
            Notification::create("No current track to save", NotificationIcon::Warning)->show();
            return;
        }
        auto t = mgr.results[mgr.currentIndex];
        bool exists = false;
        for (auto& p : mgr.playlist) if (!p.sourceUrl.empty() && p.sourceUrl == t.sourceUrl) { exists = true; break; }
        if (!exists) mgr.playlist.push_back(t);
        mgr.savePlaylist();
        Notification::create("Saved to playlist", NotificationIcon::Success)->show();
    }

    void onPlayPlaylist(CCObject*) {
        auto& mgr = MusicManager::get();
        mgr.loadPlaylist();
        if (mgr.playlist.empty()) {
            mgr.status = "Playlist is empty.";
            this->refreshUI();
            return;
        }
        mgr.results = mgr.playlist; // play from saved playlist
        if (mgr.currentIndex < 0 || mgr.currentIndex >= (int)mgr.results.size()) mgr.currentIndex = 0;
        mgr.status = "Playing playlist...";
        this->refreshUI();
        this->playCurrent();
    }

    void onTick(float dt) {
        auto& mgr = MusicManager::get();
        mgr.tick(dt);
        this->refreshUI();
    }

    std::string fmtTime(float s) {
        if (s < 0) s = 0;
        int m = (int)s / 60;
        int sec = (int)s % 60;
        char buf[32]; sprintf(buf, "%02d:%02d", m, sec);
        return buf;
    }

    void refreshUI() {
        auto& mgr = MusicManager::get();
        if (m_sourceLabel) m_sourceLabel->setString(("Source: " + mgr.provider).c_str());
        if (m_statusLabel) {
            m_statusLabel->setString(mgr.status.c_str());
            m_statusLabel->limitLabelWidth(m_mainLayer->getContentSize().width - 40.f, 0.6f, 0.1f);
        }
        std::string now = "Now listening: -";
        if (mgr.currentIndex >= 0 && mgr.currentIndex < (int)mgr.results.size()) {
            auto& t = mgr.results[mgr.currentIndex];
            now = "Now listening: " + t.title;
            if (!t.artist.empty()) now += " - " + t.artist;
        }
        if (m_nowLabel) {
            m_nowLabel->setString(now.c_str());
            m_nowLabel->limitLabelWidth(m_mainLayer->getContentSize().width - 40.f, 0.28f, 0.1f);
        }
        if (m_timeLabel) {
            std::string t = fmtTime(mgr.currentTime) + " / " + fmtTime(mgr.totalTime);
            m_timeLabel->setString(t.c_str());
        }
    }

public:
    static RGMusicPopup* create() {
        auto ret = new RGMusicPopup();
        if (ret->init(440.f, 280.f)) { ret->setup(); ret->autorelease(); return ret; }
        delete ret; return nullptr;
    }
};

class RGReuploadPopup : public geode::Popup {
protected:
    TextInput* m_urlInput = nullptr;
    CCLabelBMFont* m_status = nullptr;
    async::TaskHolder<web::WebResponse> m_task;
    bool m_loading = false;
    CCMenuItemSpriteExtra* m_cancelBtn = nullptr;
    CCMenu* m_cancelMenu = nullptr;

    bool setup() {
        this->setTitle("Reupload Song");
        auto size = m_mainLayer->getContentSize();
        auto cx = size.width / 2.f;

        auto info = CCLabelBMFont::create("Provide a TikTok or YouTube URL", "chatFont.fnt");
        info->setScale(0.6f);
        info->setPosition({cx, size.height - 55.f});
        m_mainLayer->addChild(info);

        m_urlInput = TextInput::create(300.f, "TikTok / YouTube URL");
        m_urlInput->setPosition({cx, size.height - 90.f});
        m_mainLayer->addChild(m_urlInput);

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_mainLayer->addChild(menu);
        m_cancelMenu = menu;

        auto upSpr = ButtonSprite::create("Reupload", "goldFont.fnt", "GJ_button_01.png", .8f);
        auto upBtn = CCMenuItemSpriteExtra::create(upSpr, this, menu_selector(RGReuploadPopup::onReupload));
        upBtn->setPosition({cx, 55.f});
        menu->addChild(upBtn);

        m_status = CCLabelBMFont::create("", "chatFont.fnt");
        m_status->setScale(0.55f);
        m_status->setPosition({cx, 95.f});
        m_mainLayer->addChild(m_status);

        return true;
    }

    void onReupload(CCObject*) {
        if (m_loading) return;

        if (g_reuploadCooldownActive) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - g_lastReuploadAt
            ).count();
            auto remaining = 180 - elapsed;
            if (remaining > 0) {
                auto mins = (remaining + 59) / 60;
                std::string msg = "Song reupload is on cooldown for 3 minutes. Please wait";
                if (mins > 1) msg += " about " + std::to_string(mins) + " more minutes.";
                else msg += " about 1 more minute.";
                FLAlertLayer::create("Cooldown", msg.c_str(), "OK")->show();
                return;
            }
            g_reuploadCooldownActive = false;
        }

        auto url = trimStr(m_urlInput->getString());
        if (url.empty()) { m_status->setString("Please enter a URL."); return; }
        std::string plat;
        std::string lower = url;
        for (auto& c : lower) c = (char)tolower((unsigned char)c);
        if (lower.find("tiktok.com") != std::string::npos || lower.find("vm.tiktok.com") != std::string::npos) plat = "tiktok";
        else if (lower.find("youtube.com") != std::string::npos || lower.find("youtu.be") != std::string::npos) plat = "yt";
        else { m_status->setString("Only TikTok / YouTube URLs are supported."); return; }

        g_lastReuploadAt = std::chrono::steady_clock::now();
        g_reuploadCooldownActive = true;

        m_loading = true;
        m_status->setString("Reuploading song, please wait...");

        if (!m_cancelBtn) {
            auto spr = ButtonSprite::create("Cancel", "goldFont.fnt", "GJ_button_06.png", .7f);
            m_cancelBtn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(RGReuploadPopup::onCancel));
            m_cancelBtn->setPosition({m_mainLayer->getContentSize().width/2, 25.f});
            if (m_cancelMenu) m_cancelMenu->addChild(m_cancelBtn);
        }
        m_cancelBtn->setVisible(true);

        auto req = web::WebRequest();
        std::string api = "https://rickgdps.xyz/datastore/dashboard/api/addSongv2.php?download=" + urlEncode(url) + "&plat=" + plat;
        m_task.spawn(req.get(api), [this](web::WebResponse res) {
            m_loading = false;
            if (m_cancelBtn) m_cancelBtn->setVisible(false);
            if (!res.ok()) { m_status->setString("Request failed."); return; }
            auto body = res.string().unwrapOr("");
            bool success = body.find("\"success\":true") != std::string::npos || body.find("\"success\": true") != std::string::npos;
            if (!success) {
                auto msg = extractJsonString(body, "message");
                if (msg.empty()) msg = "Reupload failed.";
                m_status->setString(msg.c_str());
                return;
            }
            auto name = extractJsonString(body, "name");
            auto id = extractJsonInt(body, "ID");
            std::string text = "Successfully reupload song!";
            if (!name.empty()) text += "\n" + name;
            if (id != 0) text += "\nSong ID: " + std::to_string(id);

            createQuickPopup(
                "Success",
                text.c_str(),
                "OK", id != 0 ? "Copy Song ID" : nullptr,
                [id](auto, bool copy) {
                    if (copy && id != 0) {
                        clipboard::write(std::to_string(id));
                        Notification::create("Song ID copied", NotificationIcon::Success)->show();
                    }
                }
            );
            m_status->setString("Success!");
        });
    }

    void onCancel(CCObject*) {
        m_task.cancel();
        m_loading = false;
        if (m_cancelBtn) m_cancelBtn->setVisible(false);
        m_status->setString("Cancelled.");
    }

public:
    static RGReuploadPopup* create() {
        auto ret = new RGReuploadPopup();
        if (ret->init(360.f, 220.f)) { ret->setup(); ret->autorelease(); return ret; }
        delete ret; return nullptr;
    }
};

class RGDMainPopup : public geode::Popup {
protected:
    bool setup() {
        this->setTitle("RGDPS Tool Utility");
        auto size = m_mainLayer->getContentSize();
        auto cx = size.width / 2.f;

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_mainLayer->addChild(menu);

        auto musicSpr = ButtonSprite::create("Listening Music", "goldFont.fnt", "GJ_button_01.png", .9f);
        auto musicBtn = CCMenuItemSpriteExtra::create(musicSpr, this, menu_selector(RGDMainPopup::onMusic));
        musicBtn->setPosition({cx, 95.f});
        menu->addChild(musicBtn);

        auto reupSpr = ButtonSprite::create("Reupload the songs", "goldFont.fnt", "GJ_button_02.png", .9f);
        auto reupBtn = CCMenuItemSpriteExtra::create(reupSpr, this, menu_selector(RGDMainPopup::onReupload));
        reupBtn->setPosition({cx, 50.f});
        menu->addChild(reupBtn);

        return true;
    }

    void onMusic(CCObject*) { if (auto p = RGMusicPopup::create()) p->show(); }
    void onReupload(CCObject*) { if (auto p = RGReuploadPopup::create()) p->show(); }

public:
    static RGDMainPopup* create() {
        auto ret = new RGDMainPopup();
        if (ret->init(300.f, 180.f)) { ret->setup(); ret->autorelease(); return ret; }
        delete ret; return nullptr;
    }
};

#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>

class $modify(RGDEditorUI, EditorUI) {
    struct Fields {
        CCMenuItemSpriteExtra* rgdBtn = nullptr;
    };

    bool init(LevelEditorLayer* lel) {
        if (!EditorUI::init(lel)) return false;
        this->addRGDButton();
        return true;
    }

    void setupCreateMenu() {
        EditorUI::setupCreateMenu();
        this->addRGDButton();
    }

    void addRGDButton() {
        CCNode* menu = this->getChildByID("toolbar-categories-menu");
        if (!menu) menu = this->getChildByID("editor-buttons-menu");
        if (!menu) menu = this->getChildByID("undo-menu");
        if (!menu) return;
        if (auto existing = menu->getChildByID("rgd-button"_spr)) {
            m_fields->rgdBtn = typeinfo_cast<CCMenuItemSpriteExtra*>(existing);
            return;
        }

        auto spr = ButtonSprite::create("RGD Tools", "goldFont.fnt", "GJ_button_04.png", .55f);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(RGDEditorUI::onRGD));
        btn->setID("rgd-button"_spr);
        menu->addChild(btn);
        if (auto m = typeinfo_cast<CCMenu*>(menu)) m->updateLayout();
        m_fields->rgdBtn = btn;
    }

    void showUI(bool show) {
        EditorUI::showUI(show);
        if (m_fields->rgdBtn) m_fields->rgdBtn->setVisible(show);
    }

    void onRGD(CCObject*) {
        if (auto p = RGDMainPopup::create()) p->show();
    }
};

class $modify(RGDEditorLayer, LevelEditorLayer) {
    void onExit() {
        MusicManager::get().stopPlayback();
        LevelEditorLayer::onExit();
    }
};

class $modify(RGEditorPause, EditorPauseLayer) {
    void onExitEditor(CCObject* sender) {
        MusicManager::get().stopPlayback();
        EditorPauseLayer::onExitEditor(sender);
    }
};

// Cache is kept during editor session; cleared manually when needed.
