#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <algorithm>
#include <cmath>
#include <vector>

using namespace geode::prelude;

// ---------------------------------------------------------------- settings
namespace cfg {
    bool enabled() { return Mod::get()->getSavedValue<bool>("enabled", true); }
    int press()    { return std::clamp(Mod::get()->getSavedValue<int>("window", 12), 0, 48); }
    int release()  { return std::clamp(Mod::get()->getSavedValue<int>("release-window", 12), 0, 48); }
    int survive()  { return std::clamp(Mod::get()->getSavedValue<int>("survive", 120), 30, 240); }
    int window(bool isPress) { return isPress ? press() : release(); }
}

// ---------------------------------------------------------------- state
constexpr int FPS = 240;
constexpr float REPLAY_SPEED = 4.f;
constexpr int LATE_FRAMES = 24;     // an input this soon after dying counts as too late
constexpr int JUMP = static_cast<int>(PlayerButton::Jump);

struct AssistInput {
    int tick;           // when it happens in the current timeline
    int original;       // when you really did it
    bool down;          // true = click, false = release
    bool player1;
};

// the game exactly as it was just before an input
struct AssistSnapshot {
    Ref<CheckpointObject> snapshot;
    AssistInput event {};
    size_t index = 0;   // position of the event in the history
    int tick = 0;
    unsigned int musicMs = 0;
    bool held[2] = {false, false};
    bool buffered[2] = {false, false};
};

struct AssistState {
    int tick = 0;                   // physics steps this attempt
    std::vector<AssistInput> history;     // jump inputs this attempt
    AssistSnapshot lastPress, lastRelease;

    // retry
    bool retrying = false;
    bool rewindPending = false;
    std::vector<AssistSnapshot> candidates; // inputs we are allowed to delay
    size_t candidate = 0;
    int offset = 0;                 // frames the candidate is delayed by
    std::vector<AssistInput> base;        // history as it was at the first death
    std::vector<AssistInput> script;      // inputs still being replayed
    size_t next = 0;
    int replayUntil = 0;            // fast-forward up to this tick

    bool injecting = false;
    AssistInput injected {};
    bool assisted = false;          // this attempt used the assist

    // short wait after a death, to see whether you were just too late
    bool waiting = false;
    bool tooLate = false;
    bool releaseCounts = false;
    bool dying = false;
    int deathTick = 0;
    PlayerObject* deadPlayer = nullptr;
    GameObject* killer = nullptr;

    void stopRetry() {
        waiting = false;
        tooLate = false;
        dying = false;
        retrying = false;
        rewindPending = false;
        candidates.clear();
        script.clear();
        base.clear();
        next = 0;
        replayUntil = 0;
    }

    void forget() {
        stopRetry();
        lastPress = {};
        lastRelease = {};
        history.clear();
    }
} s;

static bool inPlayLayer(GJBaseGameLayer* layer) {
    return PlayLayer::get() && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == layer;
}

static unsigned int stepsToMs(int steps) {
    return static_cast<unsigned int>(std::max(steps, 0) * 1000 / FPS);
}

// call right before the game handles an input
static void record(AssistInput event) {
    auto layer = PlayLayer::get();
    AssistSnapshot anchor;
    anchor.snapshot = layer->createCheckpoint();
    anchor.event = event;
    anchor.index = s.history.size();
    anchor.tick = s.tick;
    if (s.retrying) {
        // the music is out of step while fast-forwarding, so work it out
        auto const& from = s.candidates[s.candidate];
        anchor.musicMs = from.musicMs + stepsToMs(s.tick - from.tick);
    }
    else {
        anchor.musicMs = FMODAudioEngine::sharedEngine()->getMusicTimeMS(0);
    }
    PlayerObject* players[2] = {layer->m_player1, layer->m_player2};
    for (int i = 0; i < 2; i++) {
        if (!players[i]) continue;
        anchor.held[i] = players[i]->m_holdingButtons[JUMP];
        anchor.buffered[i] = players[i]->m_jumpBuffered;
    }
    s.history.push_back(event);
    (event.down ? s.lastPress : s.lastRelease) = anchor;
}

static void syncMusic() {
    auto const& from = s.candidates[s.candidate];
    FMODAudioEngine::sharedEngine()->setMusicTimeMS(
        from.musicMs + stepsToMs(s.tick - from.tick), true, 0);
}

// moves to the next delay to try; false when there is nothing left
static bool nextTry() {
    while (s.candidate < s.candidates.size()) {
        auto const& event = s.candidates[s.candidate].event;
        s.offset++;
        if (event.tick + s.offset - event.original <= cfg::window(event.down)) return true;
        s.candidate++;
        s.offset = 0;
    }
    return false;
}

// which recent inputs could be the reason for this death
static void findCandidates(PlayerObject* player) {
    s.candidates.clear();
    // releases matter most in ship, wave and robot, so try those first there
    bool releaseFirst = player->m_isShip || player->m_isDart || player->m_isRobot;
    AssistSnapshot* order[2] = {&s.lastPress, &s.lastRelease};
    if (releaseFirst) std::swap(order[0], order[1]);
    for (auto anchor : order) {
        // never go back further than your last click
        bool oldRelease = anchor == &s.lastRelease && s.lastPress.snapshot
            && anchor->index < s.lastPress.index;
        if (anchor->snapshot && !oldRelease && s.tick - anchor->event.tick <= cfg::survive()
            && cfg::window(anchor->event.down) > 0) {
            s.candidates.push_back(*anchor);
        }
    }
    s.candidate = 0;
    s.offset = 0;
    s.base = s.history;
}

// the inputs to replay, with the chosen one delayed
static void buildScript() {
    auto const& from = s.candidates[s.candidate];
    s.script.assign(s.base.begin() + from.index, s.base.end());
    s.script[0].tick += s.offset;

    bool movePair = s.script[0].down;   // a delayed click keeps its hold length
    int last = s.script[0].tick;
    for (size_t i = 1; i < s.script.size(); i++) {
        auto& event = s.script[i];
        if (movePair && !event.down && event.player1 == s.script[0].player1) {
            event.tick += s.offset;
            movePair = false;
        }
        event.tick = std::max(event.tick, last);
        last = event.tick;
    }
    s.next = 0;
}

// ---------------------------------------------------------------- gameplay
class $modify(AssistGameLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        bool relevant = cfg::enabled() && inPlayLayer(this)
            && !m_isPlatformer && button == JUMP;

        if (relevant && s.waiting) {
            // a click after dying (or letting go, in ship, wave and robot) is late
            if (down || s.releaseCounts) s.tooLate = true;
            else s.base.push_back({s.tick, s.tick, down, isPlayer1});
        }
        else if (relevant) {
            if (s.injecting) {
                record(s.injected);
            }
            else if (s.retrying && s.next < s.script.size()) {
                // still replaying: ignore new clicks, but remember letting go
                if (!down) {
                    bool alreadyThere = false;
                    for (size_t i = s.next; i < s.script.size(); i++) {
                        if (!s.script[i].down && s.script[i].player1 == isPlayer1) alreadyThere = true;
                    }
                    if (!alreadyThere) {
                        int when = std::max(s.tick, s.script.back().tick);
                        s.script.push_back({when, s.tick, false, isPlayer1});
                    }
                }
                return;
            }
            else {
                // a new input of yours: keep what has happened so far
                s.stopRetry();
                record({s.tick, s.tick, down, isPlayer1});
            }
        }

        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (!isHalfTick && inPlayLayer(this)) {
            s.tick++;

            if (s.retrying && !s.rewindPending) {
                while (s.next < s.script.size() && s.script[s.next].tick <= s.tick) {
                    s.injected = s.script[s.next++];
                    s.injected.tick = s.tick;
                    s.injecting = true;
                    this->handleButton(s.injected.down, JUMP, s.injected.player1);
                    s.injecting = false;
                }

                // lived long enough after the delayed input: keep this timeline
                if (s.next > 0 && s.tick - s.script[0].tick > cfg::survive()) {
                    if (s.tick < s.replayUntil) syncMusic();
                    s.stopRetry();
                }
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void update(float dt) {
        bool replaying = inPlayLayer(this) && s.retrying && s.tick < s.replayUntil;
        GJBaseGameLayer::update(replaying ? dt * REPLAY_SPEED : dt);
        if (replaying && s.retrying && s.tick >= s.replayUntil) {
            s.replayUntil = 0;
            syncMusic();
        }
    }
};

class $modify(AssistPlayLayer, PlayLayer) {
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // GD kills an invisible spike at level start on purpose
        if (object == m_anticheatSpike) return PlayLayer::destroyPlayer(player, object);

        // already waiting or rewinding
        if (s.waiting || s.rewindPending) return;

        if (cfg::enabled() && !s.dying && !player->m_isDead) {
            if (!s.retrying) {
                findCandidates(player);
                if (!s.candidates.empty()) {
                    s.waiting = true;
                    s.deathTick = s.tick;
                    s.deadPlayer = player;
                    s.killer = object;
                    s.releaseCounts = player->m_isShip || player->m_isDart || player->m_isRobot;
                    s.assisted = true;
                    return;
                }
            }
            else {
                if (s.next == 0) {
                    // died before the delayed input: more delay cannot help
                    s.candidate++;
                    s.offset = 0;
                }
                if (nextTry()) {
                    s.rewindPending = true;
                    return;
                }
            }
        }

        s.forget();
        // keep assisted runs out of your records
        bool wasTest = m_isTestMode;
        if (s.assisted) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = wasTest;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);

        if (s.waiting) {
            if (!s.tooLate && s.tick < s.deathTick + LATE_FRAMES) return;
            s.waiting = false;
            if (!s.tooLate && nextTry()) {
                s.retrying = true;
                s.rewindPending = true;
                s.replayUntil = s.deathTick;
            }
            else {
                s.dying = true;
                this->destroyPlayer(s.deadPlayer, s.killer);
                return;
            }
        }
        if (!s.rewindPending) return;

        auto const& from = s.candidates[s.candidate];
        this->loadFromCheckpoint(from.snapshot);

        PlayerObject* players[2] = {m_player1, m_player2};
        for (int i = 0; i < 2; i++) {
            if (!players[i]) continue;
            players[i]->m_holdingButtons[JUMP] = from.held[i];
            players[i]->m_jumpBuffered = from.buffered[i];
        }

        // inputs from this point on get saved again as they are replayed
        if (s.lastPress.index >= from.index) s.lastPress = {};
        if (s.lastRelease.index >= from.index) s.lastRelease = {};

        s.tick = from.tick;
        s.history.assign(s.base.begin(), s.base.begin() + from.index);
        buildScript();
        s.rewindPending = false;
        s.assisted = true;
        syncMusic();
    }

    void levelComplete() {
        bool wasTest = m_isTestMode;
        if (s.assisted) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = wasTest;
        s.forget();
    }

    void resetLevel() {
        s.forget();
        s.tick = 0;
        s.assisted = false;
        PlayLayer::resetLevel();
    }

    void onQuit() {
        s.forget();
        PlayLayer::onQuit();
    }
};

// ---------------------------------------------------------------- menu
class AssistPopup : public Popup {
protected:
    struct Row {
        char const* key;
        int min, max;
        Slider* slider = nullptr;
        CCLabelBMFont* label = nullptr;
    };
    Row m_rows[3] = {{"window", 0, 48}, {"release-window", 0, 48}, {"survive", 30, 240}};

    bool setup() {
        if (!Popup::init(360.f, 300.f)) return false;
        this->setTitle("Timing Assist");

        // on / off
        auto toggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(AssistPopup::onToggle), .8f);
        toggle->toggle(cfg::enabled());
        toggle->setPosition({135.f, 242.f});
        m_buttonMenu->addChild(toggle);
        this->addText("Enabled", "bigFont.fnt", {205.f, 242.f}, .55f);

        this->addRow(0, 195.f, cfg::press());
        this->addRow(1, 125.f, cfg::release());
        this->addRow(2, 55.f, cfg::survive());

        this->addText("240 frames = 1 second", "chatFont.fnt", {180.f, 16.f}, .6f);
        return true;
    }

    CCLabelBMFont* addText(char const* text, char const* font, CCPoint pos, float scale) {
        auto label = CCLabelBMFont::create(text, font);
        label->setScale(scale);
        label->setPosition(pos);
        m_mainLayer->addChild(label, 1);
        return label;
    }

    void addRow(int i, float y, int value) {
        auto& row = m_rows[i];

        auto panel = extension::CCScale9Sprite::create("square02b_001.png");
        panel->setColor({0, 0, 0});
        panel->setOpacity(80);
        panel->setScale(.5f);
        panel->setContentSize({640.f, 128.f});
        panel->setPosition({180.f, y - 5.f});
        m_mainLayer->addChild(panel);

        row.label = this->addText("", "goldFont.fnt", {180.f, y + 12.f}, .6f);

        row.slider = Slider::create(this, menu_selector(AssistPopup::onSlider), .8f);
        row.slider->setPosition({180.f, y - 15.f});
        row.slider->setTag(i);
        m_mainLayer->addChild(row.slider, 1);

        for (int step : {-1, 1}) {
            auto spr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
            spr->setScale(.55f);
            spr->setFlipX(step > 0);
            auto btn = CCMenuItemSpriteExtra::create(
                spr, this, menu_selector(AssistPopup::onArrow));
            btn->setTag(i * 10 + (step > 0 ? 1 : 0));
            btn->setPosition({180.f + step * 135.f, y - 8.f});
            m_buttonMenu->addChild(btn);
        }

        this->setRow(i, value);
    }

    void setRow(int i, int value, bool moveThumb = true) {
        auto& row = m_rows[i];
        value = std::clamp(value, row.min, row.max);
        Mod::get()->setSavedValue<int>(row.key, value);
        std::string text;
        if (i == 2) text = fmt::format("Must survive: {} frames", value);
        else text = fmt::format("Early {}: {} frames ({} ms)",
            i == 0 ? "click" : "release", value, value * 1000 / FPS);
        row.label->setString(text.c_str());
        row.label->limitLabelWidth(290.f, .6f, .2f);
        if (moveThumb) {
            row.slider->setValue(static_cast<float>(value - row.min) / (row.max - row.min));
            row.slider->updateBar();
        }
    }

    int value(int i) {
        return i == 0 ? cfg::press() : i == 1 ? cfg::release() : cfg::survive();
    }

    void onSlider(CCObject*) {
        for (int i = 0; i < 3; i++) {
            auto& row = m_rows[i];
            if (!row.slider) continue;
            int value = row.min + static_cast<int>(
                std::lround(row.slider->getThumb()->getValue() * (row.max - row.min)));
            int saved = this->value(i);
            if (value != saved) this->setRow(i, value, false);
        }
    }

    void onArrow(CCObject* sender) {
        int tag = sender->getTag();
        int i = tag / 10;
        int current = this->value(i);
        this->setRow(i, current + (tag % 10 ? 1 : -1));
    }

    void onToggle(CCObject*) {
        // the toggler flips its picture after this runs, so flip the saved value
        Mod::get()->setSavedValue<bool>("enabled", !cfg::enabled());
        s.forget();
    }

public:
    static AssistPopup* create() {
        auto ret = new AssistPopup();
        if (ret->setup()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class $modify(AssistPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = this->getChildByID("right-button-menu");
        if (!menu) return;
        auto spr = ButtonSprite::create("TA");
        spr->setScale(.6f);
        auto btn = CCMenuItemSpriteExtra::create(
            spr, this, menu_selector(AssistPauseLayer::onAssist));
        btn->setID("timing-assist-button"_spr);
        menu->addChild(btn);
        menu->updateLayout();
    }

    void onAssist(CCObject*) {
        AssistPopup::create()->show();
    }
};
