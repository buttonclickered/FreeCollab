// FreeCollab - live collaborative level editing for Geometry Dash (Geode v6 / GD 2.2091)
//
// UI: in the editor, open the pause menu and press the "Collab" button (bottom right).
//     Type a room code, press Join. Everyone with the same code edits together.
//
// Rooms belong to ONE level. The first person to join a room claims it for their level
// (by level name). Anyone who joins from a different level gets that room's level opened
// (or created, if they don't have one) so the host's objects load into a matching level,
// and their own level is saved and left alone.
//
// If the room already has objects but nobody recorded a level for it (for example the host
// is on an older version), the joiner gets their own blank "Collab - <room>" level, so
// only the person joining has to update.
//
// Collab levels: "New collab level" makes a named level (with description and optional
// password) that shows highlighted in your level list. Friends join with the name + password.
// Level settings (speed, gamemode, colors...) are shared when someone joins a room.
// A copy of the level is saved on every player's computer every couple of minutes
// (and just before another player's objects are merged in): Collab > Backups opens the folder.
//
// Sync: every second we push local changes to Supabase and pull other people's changes.
// Remote changes never touch an object you currently have selected (that used to crash);
// they are held back and applied as soon as you deselect it.

#include <Geode/Geode.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/LevelCell.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

// Public values (the publishable key is meant to be public). Change if you move projects.
static constexpr auto SUPABASE_URL = "https://qobayzqeiltrqairxmuj.supabase.co";
static constexpr auto SUPABASE_KEY = "sb_publishable_rAImNNuAr9h0WmUyl54DDw_I8cIfPN4";
static constexpr float SYNC_INTERVAL = 1.0f;
static constexpr size_t PULL_LIMIT = 500;

// ---------- helpers ----------

static std::string randomHex(size_t n = 16) {
    static std::mt19937_64 rng{std::random_device{}()};
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) s += hex[rng() & 0xF];
    return s;
}

static std::string sanitize(std::string const& in) {
    std::string out;
    for (char c : in) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') out += c;
    }
    return out;
}

// Escape a string for use inside a JSON "..." value.
static std::string jsonEscape(std::string const& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) out += fmt::format("\\u{:04x}", static_cast<unsigned>(c));
                else out += static_cast<char>(c);
        }
    }
    return out;
}

// Stable (platform independent) 64-bit hash, used to turn "name + password" into a room key.
static std::string fnvHex(std::string const& in) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : in) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return fmt::format("{:016x}", h);
}

// With a password the room key is the name plus a hash of name+password, so the password
// itself is never stored and the key can't be guessed from the name alone.
// With no password it is just the (sanitized) name, which keeps old plain room codes working.
static std::string roomKeyFor(std::string const& name, std::string const& password) {
    auto base = sanitize(name);
    for (auto& c : base) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (base.empty() || password.empty()) return base;
    return base + "-" + fnvHex("fc1|" + base + "|" + password) + fnvHex("fc2|" + password + "|" + base);
}

static std::string oneLine(std::string in) {
    for (auto& c : in) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return in;
}

static std::string baseUrl() {
    return std::string(SUPABASE_URL) + "/rest/v1/collab_objects";
}

static web::WebRequest makeRequest() {
    web::WebRequest req;
    // new sb_publishable_ keys are not JWTs: send them ONLY in the apikey header
    req.header("apikey", SUPABASE_KEY);
    req.header("Content-Type", "application/json");
    return req;
}

// A room's level is stored as one extra row in a separate "<room>~meta" room.
// "~" can't appear in a real room code, and older versions never read that room,
// so this doesn't disturb them.
static std::string metaRoom(std::string const& room) { return room + "~meta"; }
static constexpr auto META_UID = "level";

// ---------- per-object stable id ----------

class $modify(CollabObject, GameObject) {
    struct Fields {
        std::string collabId;
    };
};

static std::string& idOf(GameObject* obj) {
    return static_cast<CollabObject*>(obj)->m_fields->collabId;
}

// ---------- shared sync state (one editor open at a time) ----------

namespace {
    // a remote change we couldn't apply yet because the object is selected locally
    struct Deferred {
        std::string data;
        bool deleted = false;
    };

    struct SyncState {
        std::string clientId = randomHex(12);
        std::string room; // empty = not in a room
        long long lastSeq = 0;
        bool pushInFlight = false;
        bool pullInFlight = false;
        int joinGen = 0; // bumped on every join/leave so stale network replies are ignored
        // last time the editor's sync timer fired; if it stops, the editor is gone
        std::chrono::steady_clock::time_point lastTick{};
        // when this editor opened; remote objects are not built during the first moments
        std::chrono::steady_clock::time_point editorOpened{};
        // uid -> last save string we know the server has (or applied locally); "" = deleted
        std::unordered_map<std::string, std::string> synced;
        // batch currently being pushed
        std::unordered_map<std::string, std::string> pending;
        // uid -> remote change waiting for the local user to deselect the object
        std::unordered_map<std::string, Deferred> deferred;
        // false until we've matched our own objects against what the room already has.
        // Nothing is uploaded before that, otherwise every object would be added twice.
        bool reconciled = false;
        // level settings (speed, gamemode, colors...) as last seen, to spot changes
        std::string lastSettings;
        bool settingsReady = false;
        std::chrono::steady_clock::time_point lastBackup{};
        size_t lastBackupHash = 0;
    };
    SyncState S;
    async::TaskHolder<web::WebResponse> pushHolder;
    async::TaskHolder<web::WebResponse> pullHolder;
    async::TaskHolder<web::WebResponse> metaHolder;
    async::TaskHolder<web::WebResponse> metaWriteHolder;
    async::TaskHolder<web::WebResponse> probeHolder;
    async::TaskHolder<web::WebResponse> infoHolder;
    async::TaskHolder<web::WebResponse> settingsHolder;
    async::TaskHolder<web::WebResponse> infoGetHolder;
    async::TaskHolder<web::WebResponse> settingsGetHolder;
}

// The crash on joining happened while the editor was still setting itself up (it was
// drawing a just-built object). So we give a freshly opened editor a few seconds to finish
// before any remote object is built into it. Nothing is lost: lastSeq isn't advanced.
static constexpr int SETTLE_SECONDS = 4;
static bool editorSettled() {
    return std::chrono::steady_clock::now() - S.editorOpened > std::chrono::seconds(SETTLE_SECONDS);
}

static bool editorAlive() {
    return std::chrono::steady_clock::now() - S.lastTick < std::chrono::seconds(5);
}

static std::string levelNameOf(LevelEditorLayer* editor) {
    if (!editor || !editor->m_level) return "";
    return std::string(editor->m_level->m_levelName);
}

static void resetSync() {
    pushHolder.cancel();
    pullHolder.cancel();
    S.lastSeq = 0;
    S.pushInFlight = S.pullInFlight = false;
    S.synced.clear();
    S.pending.clear();
    S.deferred.clear();
    S.reconciled = false;
    S.settingsReady = false;
    S.lastSettings.clear();
}

// ---------- small room-info rows (level name, description, level settings) ----------

// Read one row of a room's "~meta" room. done(ok, exists, data)
static void fetchMeta(
    async::TaskHolder<web::WebResponse>& holder,
    std::string const& room, std::string const& uid,
    std::function<void(bool, bool, std::string)> done
) {
    auto url = fmt::format(
        "{}?room=eq.{}&uid=eq.{}&select=data&limit=1",
        baseUrl(), room + "~meta", uid
    );
    holder.spawn(
        makeRequest().get(url),
        [done](web::WebResponse res) {
            if (!res.ok()) {
                done(false, false, "");
                return;
            }
            auto json = res.json().unwrapOr(matjson::Value());
            if (json.isArray()) {
                for (auto const& row : json) {
                    done(true, true, row["data"].asString().unwrapOr(""));
                    return;
                }
            }
            done(true, false, "");
        }
    );
}

// Write one row of a room's "~meta" room. overwrite=false keeps an existing row.
static void putMeta(
    async::TaskHolder<web::WebResponse>& holder,
    std::string const& room, std::string const& uid, std::string const& data,
    bool overwrite, std::function<void(bool)> done = {}
) {
    auto body = fmt::format(
        R"([{{"room":"{}","uid":"{}","data":"{}","deleted":false,"author":"{}"}}])",
        jsonEscape(room + "~meta"), jsonEscape(uid), jsonEscape(data), S.clientId
    );
    auto req = makeRequest();
    req.header(
        "Prefer",
        overwrite ? "resolution=merge-duplicates,return=minimal" : "resolution=ignore-duplicates,return=minimal"
    );
    req.bodyString(body);
    holder.spawn(
        req.post(baseUrl() + "?on_conflict=room,uid"),
        [done](web::WebResponse res) {
            if (!res.ok()) log::warn("FreeCollab meta write failed: {}", res.code());
            if (done) done(res.ok());
        }
    );
}

static std::string settingsOf(LevelEditorLayer* editor) {
    if (!editor || !editor->m_levelSettings) return "";
    return std::string(editor->m_levelSettings->getSaveString());
}

// The room keeps the level's description as "<name>\n<description>".
static void syncInfo(std::string const& room) {
    fetchMeta(infoGetHolder, room, "info", [room](bool ok, bool exists, std::string data) {
        if (!ok || !exists || room != S.room) return;
        auto editor = LevelEditorLayer::get();
        if (!editor || !editor->m_level) return;
        auto nl = data.find('\n');
        if (nl == std::string::npos) return;
        auto desc = data.substr(nl + 1);
        if (std::string(editor->m_level->m_levelDesc) != desc) editor->m_level->m_levelDesc = desc;
    });
}

// ---------- local backups ----------

static std::filesystem::path backupDir() {
    return std::filesystem::path(Mod::get()->getSaveDir().string()) / "backups";
}

static std::string timestampNow() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef GEODE_IS_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &tm);
    return buf;
}

// Whole level as text: settings header, then every object, each ending in ";".
static std::string levelTextOf(LevelEditorLayer* editor) {
    std::string out = settingsOf(editor) + ";";
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
        out += std::string(obj->getSaveString(editor));
        out += ";";
    }
    return out;
}

static constexpr size_t BACKUPS_TO_KEEP = 30;

// Save a copy of the level on THIS computer (only if it changed since the last copy).
static void backupLevel(LevelEditorLayer* editor) {
    if (!editor || !editor->m_objects || editor->m_objects->count() == 0) return;
    auto text = levelTextOf(editor);
    auto h = std::hash<std::string>{}(text);
    if (h == S.lastBackupHash) return;
    S.lastBackupHash = h;

    namespace fs = std::filesystem;
    std::error_code ec;
    auto dir = backupDir();
    fs::create_directories(dir, ec);
    auto name = sanitize(levelNameOf(editor));
    if (name.empty()) name = "level";
    auto file = dir / (name + "_" + timestampNow() + ".txt");
    {
        std::ofstream f(file, std::ios::binary);
        if (!f) {
            log::warn("FreeCollab: couldn't write backup {}", file.string());
            return;
        }
        f << text;
    }
    std::vector<fs::path> mine;
    for (auto const& entry : fs::directory_iterator(dir, ec)) {
        if (entry.path().filename().string().rfind(name + "_", 0) == 0) mine.push_back(entry.path());
    }
    std::sort(mine.begin(), mine.end());
    while (mine.size() > BACKUPS_TO_KEEP) {
        fs::remove(mine.front(), ec);
        mine.erase(mine.begin());
    }
    log::info("FreeCollab: backup saved ({} files kept for this level)", std::min(mine.size(), BACKUPS_TO_KEEP));
}

static void joinRoom(std::string const& room) {
    resetSync();
    S.room = room;
    Mod::get()->setSavedValue<std::string>("room-code", room);
    syncInfo(room);
}

// Is the editor pause menu open right now? Remote changes wait until it closes: joining
// always happens from that menu, and building objects while it is open is a likely crash.
static bool pauseMenuOpen() {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene || !scene->getChildren()) return false;
    for (auto child : CCArrayExt<CCNode*>(scene->getChildren())) {
        if (typeinfo_cast<EditorPauseLayer*>(child)) return true;
        if (child->getChildren()) {
            for (auto sub : CCArrayExt<CCNode*>(child->getChildren())) {
                if (typeinfo_cast<EditorPauseLayer*>(sub)) return true;
            }
        }
    }
    return false;
}

// ---------- apply remote changes ----------

// Is this object selected in the editor right now? Touching a selected object (deleting
// or recreating it) leaves the editor UI pointing at freed memory, which crashes.
static bool isSelected(LevelEditorLayer* editor, GameObject* obj) {
    auto ui = editor->m_editorUI;
    if (!ui) return false;
    if (ui->m_selectedObject == obj) return true;
    return ui->m_selectedObjects && ui->m_selectedObjects->containsObject(obj);
}

static std::unordered_map<std::string, GameObject*> buildIndex(LevelEditorLayer* editor) {
    std::unordered_map<std::string, GameObject*> byId;
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
        if (!idOf(obj).empty()) byId[idOf(obj)] = obj;
    }
    return byId;
}

// Apply one remote change. Returns false if it had to be held back.
static bool applyOne(
    LevelEditorLayer* editor,
    std::unordered_map<std::string, GameObject*>& byId,
    std::string const& uid, std::string const& data, bool deleted,
    bool fromDeferred = false
) {
    auto found = byId.find(uid);

    if (found == byId.end() && fromDeferred) {
        // the local user already removed it themselves; don't bring it back
        S.deferred.erase(uid);
        return true;
    }

    if (found != byId.end() && isSelected(editor, found->second)) {
        S.deferred[uid] = Deferred{data, deleted};
        return false;
    }

    S.deferred.erase(uid);

    if (found != byId.end()) {
        editor->removeObject(found->second, true); // API: removeObject(GameObject*, bool noUndo)
        byId.erase(found);
    }

    if (deleted) {
        S.synced[uid] = "";
        return true;
    }

    log::info("FreeCollab: creating {} <- {}", uid, data.substr(0, 60));
    // API: createObjectsFromString(std::string const&, bool noUndo, bool noLimit) -> CCArray*
    auto created = editor->createObjectsFromString(data, true, true);
    if (created && created->count() > 0) {
        auto obj = static_cast<GameObject*>(created->objectAtIndex(0));
        idOf(obj) = uid;
        byId[uid] = obj;
        // store OUR normalized form so we don't echo it back as a "local change"
        S.synced[uid] = std::string(obj->getSaveString(editor));
    } else {
        S.synced[uid] = data;
    }
    return true;
}

static void flushDeferred(LevelEditorLayer* editor, std::unordered_map<std::string, GameObject*>& byId) {
    if (S.deferred.empty()) return;
    std::vector<std::string> ids;
    for (auto const& kv : S.deferred) ids.push_back(kv.first);
    for (auto const& id : ids) {
        auto it = S.deferred.find(id);
        if (it == S.deferred.end()) continue;
        Deferred d = it->second; // copy: applyOne edits the map
        applyOne(editor, byId, id, d.data, d.deleted, true);
    }
}

// "1,<type>,2,<x>,3,<y>" of a save string: identifies an object by type and position.
static std::string objKey(std::string const& s) {
    std::string type, x, y;
    std::vector<std::string> t;
    size_t start = 0;
    while (start <= s.size()) {
        auto end = s.find(',', start);
        if (end == std::string::npos) end = s.size();
        t.push_back(s.substr(start, end - start));
        start = end + 1;
    }
    for (size_t i = 0; i + 1 < t.size(); i += 2) {
        if (t[i] == "1") type = t[i + 1];
        else if (t[i] == "2") x = t[i + 1];
        else if (t[i] == "3") y = t[i + 1];
    }
    if (type.empty()) return "";
    return type + "|" + x + "|" + y;
}

// Our own objects have no collab id yet (ids aren't saved in the level), so before the first
// upload we match them to the objects the room already has. Matching ones just adopt the
// room's id instead of being added a second time. Returns the uids that are fully handled.
static std::unordered_set<std::string> reconcile(LevelEditorLayer* editor, matjson::Value const& rows) {
    std::unordered_set<std::string> handled;
    std::unordered_multimap<std::string, GameObject*> local;
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
        if (idOf(obj).empty()) local.emplace(objKey(std::string(obj->getSaveString(editor))), obj);
    }
    for (auto const& row : rows) {
        auto uid = row["uid"].asString().unwrapOr("");
        auto data = row["data"].asString().unwrapOr("");
        if (uid.empty() || data.empty() || row["deleted"].asBool().unwrapOr(false)) continue;
        auto key = objKey(data);
        if (key.empty()) continue;
        auto it = local.find(key);
        if (it == local.end()) continue;
        auto obj = it->second;
        local.erase(it);
        idOf(obj) = uid;
        if (std::string(obj->getSaveString(editor)) == data) {
            S.synced[uid] = data; // identical: nothing to do
            handled.insert(uid);
        }
        // if it differs, the room's newer version replaces ours in the normal pass below
    }
    return handled;
}

// Returns how many rows the server sent.
static size_t applyRemote(LevelEditorLayer* editor, matjson::Value const& rows) {
    if (!rows.isArray()) return 0;

    std::unordered_set<std::string> handled;
    if (!S.reconciled) handled = reconcile(editor, rows);

    auto byId = buildIndex(editor);
    size_t count = 0;

    for (auto const& row : rows) {
        count++;
        auto uid = row["uid"].asString().unwrapOr("");
        auto author = row["author"].asString().unwrapOr("");
        auto data = row["data"].asString().unwrapOr("");
        bool deleted = row["deleted"].asBool().unwrapOr(false);
        long long seq = row["seq"].asInt().unwrapOr(0);
        if (seq > S.lastSeq) S.lastSeq = seq;
        if (uid.empty() || author == S.clientId) continue;
        if (handled.count(uid)) continue;

        applyOne(editor, byId, uid, data, deleted);
    }

    flushDeferred(editor, byId);
    // the first full pass over the room is done: from now on our changes can be uploaded
    if (count < PULL_LIMIT) S.reconciled = true;
    return count;
}

// ---------- pull ----------

static void doPull() {
    if (S.pullInFlight) return;
    S.pullInFlight = true;

    auto room = S.room;
    auto url = fmt::format(
        "{}?room=eq.{}&seq=gt.{}&order=seq.asc&limit={}",
        baseUrl(), room, S.lastSeq, PULL_LIMIT
    );

    pullHolder.spawn(
        makeRequest().get(url),
        [room](web::WebResponse res) { // runs on the main thread
            S.pullInFlight = false;
            if (room != S.room) return; // left or switched rooms meanwhile
            if (!res.ok()) {
                log::warn("FreeCollab pull failed: {}", res.code());
                return;
            }
            // if the editor was closed while we waited, its sync timer stopped
            if (!editorAlive()) return;
            auto editor = LevelEditorLayer::get();
            if (!editor || !editor->m_editorUI) return;
            // don't touch objects during a playtest; lastSeq isn't advanced, so we re-pull later
            if (editor->m_playbackMode == PlaybackMode::Playing) return;
            // same for the pause menu; we re-pull after it closes
            if (pauseMenuOpen()) return;
            // and wait for a freshly opened editor to settle
            if (!editorSettled()) return;

            auto json = res.json().unwrapOr(matjson::Value());
            if (!S.reconciled) {
                backupLevel(editor); // a copy of YOUR level from before the room's objects are merged in
                S.lastBackup = std::chrono::steady_clock::now();
            }
            auto n = applyRemote(editor, json);
            if (n > 0) log::info("FreeCollab: pulled {} rows, lastSeq now {}", n, S.lastSeq);
            if (n >= PULL_LIMIT) doPull(); // more rows waiting (big level): keep going
        }
    );
}

// ---------- push (diff local objects vs last synced) ----------

static void doPush(LevelEditorLayer* editor) {
    if (S.pushInFlight) return;
    if (!S.reconciled) return; // wait until we've matched our objects against the room's

    std::unordered_map<std::string, std::string> changes;
    std::unordered_map<std::string, bool> seen;

    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
        auto& id = idOf(obj);
        if (id.empty()) id = randomHex(16);
        seen[id] = true;

        std::string data = obj->getSaveString(editor);
        auto f = S.synced.find(id);
        if (f == S.synced.end() || f->second != data) changes[id] = data;
    }
    for (auto const& [id, data] : S.synced) {
        if (!data.empty() && !seen.count(id)) changes[id] = "";
    }
    if (changes.empty()) return;

    std::string body = "[";
    bool first = true;
    for (auto const& [id, data] : changes) {
        if (!first) body += ",";
        first = false;
        body += fmt::format(
            R"({{"room":"{}","uid":"{}","data":"{}","deleted":{},"author":"{}"}})",
            jsonEscape(S.room), jsonEscape(id), jsonEscape(data),
            data.empty() ? "true" : "false", S.clientId
        );
        // the local user changed this object themselves, so their version wins
        S.deferred.erase(id);
    }
    body += "]";

    S.pushInFlight = true;
    S.pending = std::move(changes);

    auto req = makeRequest();
    req.header("Prefer", "resolution=merge-duplicates,return=minimal");
    req.bodyString(body);

    pushHolder.spawn(
        req.post(baseUrl() + "?on_conflict=room,uid"),
        [](web::WebResponse res) { // runs on the main thread
            S.pushInFlight = false;
            if (res.ok()) {
                for (auto const& [id, data] : S.pending) S.synced[id] = data;
            } else {
                log::warn("FreeCollab push failed: {}", res.code());
            }
            S.pending.clear();
        }
    );
}

// ---------- room <-> level matching ----------

// Name of the blank level a joiner gets when the room has objects but no recorded level.
static std::string copyLevelName(std::string const& room) { return "Collab - " + room; }

// Ask the server which level a room belongs to.
// done(ok, exists, levelName)
static void fetchRoomLevel(
    std::string const& room,
    std::function<void(bool, bool, std::string)> done
) {
    auto url = fmt::format(
        "{}?room=eq.{}&uid=eq.{}&select=data&limit=1",
        baseUrl(), metaRoom(room), META_UID
    );
    metaHolder.spawn(
        makeRequest().get(url),
        [done](web::WebResponse res) {
            if (!res.ok()) {
                log::warn("FreeCollab room lookup failed: {}", res.code());
                done(false, false, "");
                return;
            }
            auto json = res.json().unwrapOr(matjson::Value());
            bool exists = false;
            std::string name;
            if (json.isArray()) {
                for (auto const& row : json) {
                    name = row["data"].asString().unwrapOr("");
                    exists = true;
                    break;
                }
            }
            done(true, exists, name);
        }
    );
}

// Does the room already have any objects in it? done(ok, hasObjects)
static void fetchRoomHasObjects(
    std::string const& room,
    std::function<void(bool, bool)> done
) {
    auto url = fmt::format("{}?room=eq.{}&select=uid&limit=1", baseUrl(), room);
    probeHolder.spawn(
        makeRequest().get(url),
        [done](web::WebResponse res) {
            if (!res.ok()) {
                log::warn("FreeCollab room check failed: {}", res.code());
                done(false, false);
                return;
            }
            auto json = res.json().unwrapOr(matjson::Value());
            bool has = false;
            if (json.isArray()) {
                for (auto const& row : json) {
                    (void)row;
                    has = true;
                    break;
                }
            }
            done(true, has);
        }
    );
}

// Claim a room for a level. If someone already claimed it, the server keeps theirs.
static void claimRoom(std::string const& room, std::string const& levelName, std::function<void(bool)> done = {}) {
    auto body = fmt::format(
        R"([{{"room":"{}","uid":"{}","data":"{}","deleted":false,"author":"{}"}}])",
        jsonEscape(metaRoom(room)), META_UID, jsonEscape(levelName), S.clientId
    );
    auto req = makeRequest();
    req.header("Prefer", "resolution=ignore-duplicates,return=minimal");
    req.bodyString(body);
    metaWriteHolder.spawn(
        req.post(baseUrl() + "?on_conflict=room,uid"),
        [done](web::WebResponse res) {
            if (!res.ok()) log::warn("FreeCollab room claim failed: {}", res.code());
            if (done) done(res.ok());
        }
    );
}

// ---------- the player's collab levels (highlighted in the level list) ----------
// Stored as lines of "room<TAB>level name" in one saved value.

struct CollabEntry {
    std::string room, name;
};

static std::vector<CollabEntry> loadCollabs() {
    std::vector<CollabEntry> out;
    auto raw = Mod::get()->getSavedValue<std::string>("collab-levels", "");
    size_t start = 0;
    while (start < raw.size()) {
        auto end = raw.find('\n', start);
        if (end == std::string::npos) end = raw.size();
        auto line = raw.substr(start, end - start);
        auto tab = line.find('\t');
        if (tab != std::string::npos) out.push_back({line.substr(0, tab), line.substr(tab + 1)});
        start = end + 1;
    }
    return out;
}

static void saveCollabs(std::vector<CollabEntry> const& list) {
    std::string raw;
    for (auto const& e : list) raw += e.room + "\t" + oneLine(e.name) + "\n";
    Mod::get()->setSavedValue<std::string>("collab-levels", raw);
}

static void registerCollab(std::string const& room, std::string const& name) {
    auto list = loadCollabs();
    for (auto& e : list) {
        if (e.room == room) {
            e.name = name;
            saveCollabs(list);
            return;
        }
    }
    list.push_back({room, name});
    saveCollabs(list);
}

static bool isCollabName(std::string const& name) {
    for (auto const& e : loadCollabs()) {
        if (e.name == name) return true;
    }
    return false;
}

static bool isCollabRoom(std::string const& room) {
    for (auto const& e : loadCollabs()) {
        if (e.room == room) return true;
    }
    return false;
}

static GJGameLevel* findLocalLevel(std::string const& name) {
    auto manager = LocalLevelManager::get();
    if (!manager || !manager->m_localLevels) return nullptr;
    for (auto lvl : CCArrayExt<GJGameLevel*>(manager->m_localLevels)) {
        if (std::string(lvl->m_levelName) == name) return lvl;
    }
    return nullptr;
}

// Someone renamed the room's level: rename our local copy to match instead of making a new one.
static void adoptRename(std::string const& room, std::string const& roomLevel) {
    if (roomLevel.empty()) return;
    auto list = loadCollabs();
    for (auto& e : list) {
        if (e.room != room || e.name == roomLevel) continue;
        if (auto lvl = findLocalLevel(e.name)) {
            if (!findLocalLevel(roomLevel)) lvl->m_levelName = roomLevel;
        }
        e.name = roomLevel;
        saveCollabs(list);
        return;
    }
}

static std::string currentLevelName(std::string const& fallback) {
    auto name = levelNameOf(LevelEditorLayer::get());
    return name.empty() ? fallback : name;
}

// Leave this level (saving it first) and open the level the room belongs to,
// creating it if this player doesn't have one with that name yet.
static void finishOpenRoomLevel(std::string const& room, std::string const& levelName, std::string const& header) {
    auto manager = LocalLevelManager::get();
    if (!manager || !manager->m_localLevels) {
        Notification::create("FreeCollab: couldn't access your levels", NotificationIcon::Error)->show();
        return;
    }

    // keep whatever the player was working on
    if (auto editor = LevelEditorLayer::get()) editor->saveLevel();

    GJGameLevel* target = nullptr;
    for (auto lvl : CCArrayExt<GJGameLevel*>(manager->m_localLevels)) {
        if (std::string(lvl->m_levelName) == levelName) {
            target = lvl;
            break;
        }
    }

    bool created = false;
    if (!target) {
        target = GJGameLevel::create();
        target->m_levelName = levelName;
        target->m_levelType = GJLevelType::Editor;
        // start with the room's level settings (speed, gamemode, colors...) but no objects
        if (!header.empty()) target->m_levelString = ZipUtils::compressString(header + ";", false, 9, 0);
        manager->m_localLevels->insertObject(target, 0);
        created = true;
    } else if (levelName.rfind("Collab - ", 0) == 0) {
        // our own joiner copy: the room holds the real data, so start it blank again
        // (otherwise its old objects would be uploaded a second time)
        target->m_levelString = header.empty() ? std::string() : ZipUtils::compressString(header + ";", false, 9, 0);
    }
    registerCollab(room, levelName); // shows up highlighted in the level list

    // Make sure nothing from the level we're leaving gets pushed into the room.
    // The new editor joins the saved room by itself once it has checked the level matches.
    ++S.joinGen;
    S.room.clear();
    resetSync();
    Mod::get()->setSavedValue<std::string>("room-code", room);

    Notification::create(
        (created ? "FreeCollab: created level \"" : "FreeCollab: opening level \"") + levelName + "\"",
        NotificationIcon::Info
    )->show();

    CCDirector::get()->replaceScene(
        CCTransitionFade::create(0.5f, LevelEditorLayer::scene(target, false))
    );
}

static void openRoomLevel(std::string const& room, std::string const& levelName) {
    // grab the room's level settings first so the new copy starts with the same speed/colors/etc
    fetchMeta(settingsGetHolder, room, "settings", [room, levelName](bool ok, bool exists, std::string data) {
        finishOpenRoomLevel(room, levelName, (ok && exists) ? data : std::string());
    });
}

// Player pressed Join.
static void beginJoin(std::string const& room) {
    if (S.room == room) {
        Notification::create("FreeCollab: you're already in this room", NotificationIcon::Info)->show();
        return;
    }
    auto myLevel = levelNameOf(LevelEditorLayer::get());
    int gen = ++S.joinGen;
    Notification::create("FreeCollab: checking room...", NotificationIcon::Loading)->show();

    fetchRoomLevel(room, [room, myLevel, gen](bool ok, bool exists, std::string roomLevel) {
        if (gen != S.joinGen) return; // superseded
        if (!ok) {
            Notification::create("FreeCollab: couldn't reach the server", NotificationIcon::Error)->show();
            return;
        }
        if (exists) {
            adoptRename(room, roomLevel);
            auto me = currentLevelName(myLevel);
            if (roomLevel.empty() || roomLevel == me) {
                joinRoom(room);
                Notification::create("FreeCollab: joined room " + room, NotificationIcon::Success)->show();
            } else {
                openRoomLevel(room, roomLevel); // the room is for a different level
            }
            return;
        }
        // No level recorded: either a brand-new room, or one made by an older version.
        fetchRoomHasObjects(room, [room, myLevel, gen](bool ok2, bool hasObjects) {
            if (gen != S.joinGen) return;
            if (!ok2) {
                Notification::create("FreeCollab: couldn't reach the server", NotificationIcon::Error)->show();
                return;
            }
            if (!hasObjects) {
                // brand new room: it belongs to the level we're in now
                joinRoom(room);
                claimRoom(room, myLevel);
                auto header = settingsOf(LevelEditorLayer::get());
                if (!header.empty()) putMeta(settingsHolder, room, "settings", header, true);
                Notification::create("FreeCollab: created room " + room, NotificationIcon::Success)->show();
            } else if (myLevel == copyLevelName(room)) {
                joinRoom(room);
                Notification::create("FreeCollab: joined room " + room, NotificationIcon::Success)->show();
            } else {
                // someone else's objects are in there: use a separate blank level, never ours
                openRoomLevel(room, copyLevelName(room));
            }
        });
    });
}

// Editor just opened and we remember a room: rejoin it only if this is the room's level.
static void autoJoin(std::string const& room, std::string const& myLevel) {
    int gen = ++S.joinGen;
    fetchRoomLevel(room, [room, myLevel, gen](bool ok, bool exists, std::string roomLevel) {
        if (gen != S.joinGen) return;
        if (!ok) {
            Notification::create("FreeCollab: couldn't check room (offline?)", NotificationIcon::Error)->show();
            return;
        }
        if (exists) adoptRename(room, roomLevel);
        auto me = currentLevelName(myLevel);
        if (exists && (roomLevel.empty() || roomLevel == me)) {
            joinRoom(room);
            Notification::create("FreeCollab: joined room " + room, NotificationIcon::Success)->show();
        } else if (exists) {
            Notification::create(
                "FreeCollab: room " + room + " is for level \"" + roomLevel + "\" - press Collab > Join to open it",
                NotificationIcon::Info
            )->show();
        } else if (myLevel == copyLevelName(room)) {
            // our joiner copy of a room whose host never recorded a level
            joinRoom(room);
            Notification::create("FreeCollab: joined room " + room, NotificationIcon::Success)->show();
        }
    });
}

// ---------- editor hook: runs the sync loop ----------

class $modify(CollabEditor, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool p1) {
        if (!LevelEditorLayer::init(level, p1)) return false;

        // start fresh each time the editor opens
        resetSync();
        S.room.clear();
        S.lastTick = std::chrono::steady_clock::now();
        S.editorOpened = S.lastTick;

        this->schedule(schedule_selector(CollabEditor::collabTick), SYNC_INTERVAL);

        // remember the last room, but only rejoin it if this is that room's level
        auto saved = Mod::get()->getSavedValue<std::string>("room-code", "");
        if (!saved.empty() && level) autoJoin(saved, std::string(level->m_levelName));
        return true;
    }

    void collabTick(float) {
        S.lastTick = std::chrono::steady_clock::now();
        if (S.room.empty()) return;
        // don't touch objects while the level is being play-tested
        if (this->m_playbackMode == PlaybackMode::Playing) return;

        doPush(this);
        doPull();

        if (S.reconciled) {
            auto now = std::chrono::steady_clock::now();
            // keep a copy of the level on this computer every couple of minutes
            if (now - S.lastBackup > std::chrono::seconds(120)) {
                S.lastBackup = now;
                backupLevel(this);
            }
            // level settings: remember what they are, and share them when they change
            auto cur = settingsOf(this);
            if (!S.settingsReady) {
                S.lastSettings = cur;
                S.settingsReady = true;
            } else if (!cur.empty() && cur != S.lastSettings) {
                S.lastSettings = cur;
                putMeta(settingsHolder, S.room, "settings", cur, true);
            }
        }

        // apply held-back remote changes as soon as the object isn't selected any more
        if (!S.deferred.empty() && !pauseMenuOpen() && editorSettled()) {
            auto byId = buildIndex(this);
            flushDeferred(this, byId);
        }
    }
};

// ---------- creating / editing collab levels ----------

static void createCollabLevel(std::string name, std::string desc, std::string pass) {
    name = oneLine(name);
    desc = oneLine(desc);
    auto room = roomKeyFor(name, pass);
    if (room.empty()) {
        Notification::create("Give the level a name (letters or numbers)", NotificationIcon::Error)->show();
        return;
    }
    if (findLocalLevel(name)) {
        Notification::create("You already have a level with that name", NotificationIcon::Error)->show();
        return;
    }
    Notification::create("FreeCollab: creating collab level...", NotificationIcon::Loading)->show();
    int gen = ++S.joinGen;
    fetchRoomLevel(room, [room, name, desc, gen](bool ok, bool exists, std::string) {
        if (gen != S.joinGen) return;
        if (!ok) {
            Notification::create("FreeCollab: couldn't reach the server", NotificationIcon::Error)->show();
            return;
        }
        if (exists) {
            Notification::create("That name + password is already taken. Use Join instead.", NotificationIcon::Error)->show();
            return;
        }
        auto manager = LocalLevelManager::get();
        if (!manager || !manager->m_localLevels) {
            Notification::create("FreeCollab: couldn't access your levels", NotificationIcon::Error)->show();
            return;
        }
        if (auto editor = LevelEditorLayer::get()) editor->saveLevel();

        auto level = GJGameLevel::create();
        level->m_levelName = name;
        level->m_levelDesc = desc;
        level->m_levelType = GJLevelType::Editor;
        manager->m_localLevels->insertObject(level, 0);
        registerCollab(room, name);

        // claim the room first, so the new editor finds it and joins by itself
        claimRoom(room, name, [room, name, desc, level](bool claimed) {
            if (!claimed) {
                Notification::create("FreeCollab: couldn't create the room", NotificationIcon::Error)->show();
                return;
            }
            putMeta(infoHolder, room, "info", name + "\n" + desc, true);
            ++S.joinGen;
            S.room.clear();
            resetSync();
            Mod::get()->setSavedValue<std::string>("room-code", room);
            Notification::create("FreeCollab: created \"" + name + "\"", NotificationIcon::Success)->show();
            CCDirector::get()->replaceScene(
                CCTransitionFade::create(0.5f, LevelEditorLayer::scene(level, false))
            );
        });
    });
}

// Change the name / description of the collab level we're in. Everyone gets it next time they join.
static void saveCollabInfo(std::string name, std::string desc) {
    name = oneLine(name);
    desc = oneLine(desc);
    auto editor = LevelEditorLayer::get();
    if (S.room.empty() || !editor || !editor->m_level || !isCollabRoom(S.room)) {
        Notification::create("Open a collab level and join it first", NotificationIcon::Error)->show();
        return;
    }
    if (name.empty()) {
        Notification::create("The level needs a name", NotificationIcon::Error)->show();
        return;
    }
    auto old = levelNameOf(editor);
    if (name != old && findLocalLevel(name)) {
        Notification::create("You already have a level with that name", NotificationIcon::Error)->show();
        return;
    }
    putMeta(metaWriteHolder, S.room, META_UID, name, true);
    putMeta(infoHolder, S.room, "info", name + "\n" + desc, true);
    editor->m_level->m_levelName = name;
    editor->m_level->m_levelDesc = desc;
    registerCollab(S.room, name);
    Notification::create("FreeCollab: saved name and description", NotificationIcon::Success)->show();
}

// ---------- UI: popups ----------
// Popups are closed a moment AFTER the button press, never inside it: the release of that
// same touch would otherwise fall through to the editor underneath.

class CreatePopup : public Popup {
protected:
    TextInput* m_name = nullptr;
    TextInput* m_desc = nullptr;
    TextInput* m_pass = nullptr;
    bool m_closing = false;

    bool init() {
        if (!Popup::init(320.f, 290.f)) return false;
        this->setTitle("New collab level");

        m_name = TextInput::create(240.f, "level name", "bigFont.fnt");
        m_name->setMaxCharCount(40);
        m_mainLayer->addChildAtPosition(m_name, Anchor::Center, {0, 75});

        m_desc = TextInput::create(240.f, "description", "bigFont.fnt");
        m_desc->setMaxCharCount(140);
        m_mainLayer->addChildAtPosition(m_desc, Anchor::Center, {0, 35});

        m_pass = TextInput::create(240.f, "password (optional)", "bigFont.fnt");
        m_pass->setPasswordMode(true);
        m_pass->setFilter("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
        m_pass->setMaxCharCount(32);
        m_mainLayer->addChildAtPosition(m_pass, Anchor::Center, {0, -5});

        auto hint = CCLabelBMFont::create("Give friends the name + password", "chatFont.fnt");
        hint->setScale(0.7f);
        m_mainLayer->addChildAtPosition(hint, Anchor::Center, {0, -40});

        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Create"), this, menu_selector(CreatePopup::onCreate)
        );
        m_buttonMenu->addChildAtPosition(btn, Anchor::Center, {0, -90});
        return true;
    }

    void onCreate(CCObject*) {
        if (m_closing) return;
        m_closing = true;
        this->runAction(CCSequence::create(
            CCDelayTime::create(0.15f),
            CCCallFunc::create(this, callfunc_selector(CreatePopup::finishLater)),
            nullptr
        ));
    }

    void finishLater() {
        createCollabLevel(m_name->getString(), m_desc->getString(), m_pass->getString());
        this->onClose(nullptr);
    }

public:
    static CreatePopup* create() {
        auto ret = new CreatePopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class InfoPopup : public Popup {
protected:
    TextInput* m_name = nullptr;
    TextInput* m_desc = nullptr;
    bool m_closing = false;

    bool init() {
        if (!Popup::init(320.f, 230.f)) return false;
        this->setTitle("Name and description");

        auto editor = LevelEditorLayer::get();
        m_name = TextInput::create(240.f, "level name", "bigFont.fnt");
        m_name->setMaxCharCount(40);
        if (editor && editor->m_level) m_name->setString(std::string(editor->m_level->m_levelName));
        m_mainLayer->addChildAtPosition(m_name, Anchor::Center, {0, 40});

        m_desc = TextInput::create(240.f, "description", "bigFont.fnt");
        m_desc->setMaxCharCount(140);
        if (editor && editor->m_level) m_desc->setString(std::string(editor->m_level->m_levelDesc));
        m_mainLayer->addChildAtPosition(m_desc, Anchor::Center, {0, 0});

        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Save"), this, menu_selector(InfoPopup::onSave)
        );
        m_buttonMenu->addChildAtPosition(btn, Anchor::Center, {0, -55});
        return true;
    }

    void onSave(CCObject*) {
        if (m_closing) return;
        m_closing = true;
        this->runAction(CCSequence::create(
            CCDelayTime::create(0.15f),
            CCCallFunc::create(this, callfunc_selector(InfoPopup::finishLater)),
            nullptr
        ));
    }

    void finishLater() {
        saveCollabInfo(m_name->getString(), m_desc->getString());
        this->onClose(nullptr);
    }

public:
    static InfoPopup* create() {
        auto ret = new InfoPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class CollabPopup : public Popup {
protected:
    TextInput* m_name = nullptr;
    TextInput* m_pass = nullptr;
    bool m_closing = false;
    std::string m_pendingRoom;
    bool m_pendingJoin = false;

    CCMenuItemSpriteExtra* addButton(char const* label, float scale, SEL_MenuHandler cb, CCPoint pos) {
        auto spr = ButtonSprite::create(label);
        spr->setScale(scale);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, cb);
        m_buttonMenu->addChildAtPosition(btn, Anchor::Center, pos);
        return btn;
    }

    bool init() {
        if (!Popup::init(320.f, 290.f)) return false;
        this->setTitle("FreeCollab");

        std::string status = "Not in a room";
        if (!S.room.empty()) status = "In room: " + levelNameOf(LevelEditorLayer::get());
        auto info = CCLabelBMFont::create(status.c_str(), "chatFont.fnt");
        info->setScale(0.8f);
        m_mainLayer->addChildAtPosition(info, Anchor::Center, {0, 100});

        m_name = TextInput::create(240.f, "level name (or room code)", "bigFont.fnt");
        m_name->setMaxCharCount(40);
        m_mainLayer->addChildAtPosition(m_name, Anchor::Center, {0, 62});

        m_pass = TextInput::create(240.f, "password (if it has one)", "bigFont.fnt");
        m_pass->setPasswordMode(true);
        m_pass->setFilter("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
        m_pass->setMaxCharCount(32);
        m_mainLayer->addChildAtPosition(m_pass, Anchor::Center, {0, 22});

        addButton("Join", 0.9f, menu_selector(CollabPopup::onJoin), {-60, -20});
        addButton("Leave", 0.9f, menu_selector(CollabPopup::onLeave), {60, -20});
        addButton("New collab level", 0.8f, menu_selector(CollabPopup::onCreate), {0, -62});
        addButton("Name / description", 0.65f, menu_selector(CollabPopup::onEditInfo), {-72, -102});
        addButton("Backups", 0.65f, menu_selector(CollabPopup::onBackups), {88, -102});
        return true;
    }

    void deferClose() {
        this->runAction(CCSequence::create(
            CCDelayTime::create(0.15f),
            CCCallFunc::create(this, callfunc_selector(CollabPopup::finishLater)),
            nullptr
        ));
    }

    void onJoin(CCObject*) {
        auto room = roomKeyFor(m_name->getString(), m_pass->getString());
        if (room.empty()) {
            Notification::create("Type the level name (or room code) first", NotificationIcon::Error)->show();
            return;
        }
        if (m_closing) return;
        m_closing = true;
        m_pendingJoin = true;
        m_pendingRoom = room;
        deferClose();
    }

    void finishLater() {
        if (m_pendingJoin) {
            m_pendingJoin = false;
            beginJoin(m_pendingRoom);
        }
        this->onClose(nullptr);
    }

    void onLeave(CCObject*) {
        if (m_closing) return;
        m_closing = true;
        ++S.joinGen; // ignore any join still in progress
        resetSync();
        S.room.clear();
        // stop rejoining this room automatically next time the editor opens
        Mod::get()->setSavedValue<std::string>("room-code", "");
        Notification::create("FreeCollab: left the room", NotificationIcon::Info)->show();
        deferClose();
    }

    void onCreate(CCObject*) {
        CreatePopup::create()->show();
    }

    void onEditInfo(CCObject*) {
        if (S.room.empty() || !isCollabRoom(S.room)) {
            Notification::create("Join a collab level first", NotificationIcon::Error)->show();
            return;
        }
        InfoPopup::create()->show();
    }

    void onBackups(CCObject*) {
        std::error_code ec;
        auto dir = backupDir();
        std::filesystem::create_directories(dir, ec);
        utils::file::openFolder(dir.string());
    }

public:
    static CollabPopup* create() {
        auto ret = new CollabPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// ---------- highlight collab levels in the level list ----------

class $modify(CollabLevelCell, LevelCell) {
    void loadLocalLevelCell() {
        LevelCell::loadLocalLevelCell();
        if (!m_level || !isCollabName(std::string(m_level->m_levelName))) return;
        if (m_backgroundLayer && !m_backgroundLayer->getChildByID("collab-tint")) {
            auto tint = CCLayerColor::create({60, 130, 255, 80});
            tint->setID("collab-tint");
            tint->setContentSize(m_backgroundLayer->getContentSize());
            m_backgroundLayer->addChild(tint);
        }
        if (m_mainLayer && !m_mainLayer->getChildByID("collab-tag")) {
            auto tag = CCLabelBMFont::create("COLLAB", "goldFont.fnt");
            tag->setID("collab-tag");
            tag->setScale(0.4f);
            tag->setPosition({m_width - 40.f, m_height - 10.f});
            m_mainLayer->addChild(tag);
        }
    }
};

// ---------- UI: "Collab" button in the editor pause menu ----------

class $modify(CollabPause, EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;

        auto spr = ButtonSprite::create("Collab");
        spr->setScale(0.8f);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(CollabPause::onCollab));

        auto menu = CCMenu::create();
        menu->addChild(btn);
        auto win = CCDirector::get()->getWinSize();
        menu->setPosition({win.width - 55.f, 30.f}); // bottom right; change if it overlaps
        this->addChild(menu);
        return true;
    }

    void onCollab(CCObject*) {
        CollabPopup::create()->show();
    }
};
