#include <fstream>
#include <stdexcept>

#include "app/desktop_buttons.h"
#include "app/keyboard_placement.h"
#include "keyboard/keyboard.h"
#include "platform/assets.h"
#include "rc/platform.h"
#include "ui/window.h"

namespace rc {
void Log(LogLevel, const char*, ...) {}
}

namespace rv {
Assets::Assets() = default;
std::string Assets::ReadText(const char* path) const {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
bool Assets::Read(const char*, std::vector<uint8_t>&) const { return false; }

// No renderer, audio device or OpenXR session is needed to record keyboard output.
void UploadImageTexture(const uint8_t*, int, int, int, bool, bool, Texture&) {}
std::vector<uint8_t> DecodeImage(const std::vector<uint8_t>&, int, int&, int&) { return {}; }
float Font::Measure(const std::string&, float, Face) const { return 0; }
float Font::Ascent(float, Face) const { return 0; }
float Font::Descent(float, Face) const { return 0; }
void UiRenderer::RectFill(const Rect&, const Color&, float) {}
void UiRenderer::RectBorder(const Rect&, const Color&, float, const Color&, float) {}
void UiRenderer::Text(const std::string&, float, float, float, const Color&, Face, Align) {}
void UiRenderer::ImageRegion(GLuint, const Rect&, float, float, float, float, const Color&) {}
Quat WindowManager::FaceTowards(const Vec3&, const Vec3&, const Quat*, const Vec3*) { return {}; }
}  // namespace rv

namespace rv::kb {

ClickPlayer::~ClickPlayer() = default;
void ClickPlayer::Load(const Assets&) {}
void ClickPlayer::SetOpen(bool) {}
void ClickPlayer::Play(const std::string&, bool) {}
void ClickPlayer::PlayHover() {}

struct KeyboardInputTest {
    static void Placement() {
        auto check = [](bool ok, const char* message) {
            if (!ok) throw std::runtime_error(message);
        };
        Pose head;
        Window left, right;
        left.kind = right.kind = WindowKind::Video;
        left.visible = right.visible = true;
        left.widthM = right.widthM = 1.6f;
        left.aspect = right.aspect = 0.5625f;
        left.pose.position = {-0.85f, 0, -2};
        right.pose.position = {0.85f, 0, -2};
        const std::vector<const Window*> screens{&left, &right};
        check(KeyboardMonitor(head, screens, &right) == &right, "recent input breaks a tie in a gap");
        head.orientation = Quat::Yaw(0.024f);
        check(KeyboardMonitor(head, screens, &right) == &left, "closer edge wins in a gap");
        head.orientation = Quat::Yaw(-0.2f);
        check(KeyboardMonitor(head, screens, &left) == &right, "direct hit beats previous input");
        left.pose.position = {0, 0, -3};
        check(KeyboardMonitor(head, screens, &left) == &right, "nearest overlapping monitor");
        right.visible = false;
        check(KeyboardMonitor(head, screens, &right) == &left, "ignore hidden screen");
        right.visible = true;
        right.pose.orientation = Quat::Yaw(kPi);
        check(KeyboardMonitor(head, screens, &right) == &left, "ignore back of screen");
        head.orientation = Quat::Yaw(kPi);
        check(!KeyboardMonitor(head, screens, &left), "no target behind the viewer");

        left.pose.position = {0, 0, -2};
        left.curveRadius = 2;
        head.orientation = Quat::Yaw(-0.395f);  // inside the arc but outside the equivalent flat screen
        right.pose = {Quat{}, {1.3f, 0, -3}};
        check(KeyboardMonitor(head, screens, &right) == &left, "direct hit on curved edge");
        head.orientation = Quat::AxisAngle({1, 0, 0}, -0.7f);
        check(!KeyboardMonitor(head, {&left}, nullptr), "far miss uses original placement");
        check(KeyboardMonitor(head, {&left}, &left) == &left, "looking down at dock after input");

        Keyboard kb;
        Window keys;
        kb.ConfChanged();
        kb.Size(keys);
        head = {};
        const float half = keys.HeightM() * 0.5f;
        const Pose p = kb.PlaceBelow(head, left, nullptr, keys.HeightM());
        const Vec3 top = p.Transform({0, half, 0});
        const float bottom = left.HeightM() * 0.5f + left.ChromeGapM() + left.ChromeHeightM();
        check(-top.y / -top.z > bottom / 2.f, "keyboard clears the screen controls in projection");
        check(Length(p.position) <= 0.73f && Dot(Normalize(p.position), p.Forward()) > 0.9f,
              "within reach and tilted toward the user");
        Window dock;
        dock.visible = true;
        dock.pose.position = {0, -0.5f, -0.9f};
        dock.aspect = 0.094f;
        check(kb.PlaceBelow(head, left, &dock, keys.HeightM()).position.y < p.position.y, "avoid dock");
        left.pose.position.y = -0.25f;
        check(kb.PlaceBelow(head, left, nullptr, keys.HeightM()).position.y < p.position.y, "follow lower edge");
        left.pose.position.y = -2.f;
        check(kb.PlaceBelow(head, left, nullptr, keys.HeightM()).position.y > -0.5f, "limit drop");
        head = {Quat::Yaw(-kPi / 2), {1, 1.6f, 2}};
        left.pose = head * Pose{Quat{}, {0, 0, -2}};
        const Pose side = kb.PlaceBelow(head, left, nullptr, keys.HeightM());
        check(Length(side.position - head.Transform(p.position)) < 1e-4f, "translated side monitor");
        head.orientation = Quat::AxisAngle({1, 0, 0}, kPi / 2);
        left.pose = head * Pose{Quat{}, {0, 0, -2}};
        check(KeyboardMonitor(head, {&left}, nullptr) == &left, "overhead monitor");
        const Pose ceiling = kb.PlaceBelow(head, left, nullptr, keys.HeightM());
        check(Length(ceiling.position - head.Transform(p.position)) < 1e-4f &&
                  Dot(ceiling.Up(), head.orientation.Rotate(p.Up())) > 0.999f,
              "looking straight up keeps the keys below the picture in the viewer's frame");
        keys.pose = side;
        kb.Size(keys);
        check(Length(keys.pose.position - side.position) < 1e-5f, "sizing does not undo a manual move");
    }

    static void Clicks() {
        Keyboard kb;
        kb.Conf().sound = "off";
        kb.SetVisible(true);
        DesktopButtons buttons;
        // Positive = down, negative = up. Mouse buttons start at 1000.
        std::vector<int> events;
        auto send = [&](const nlohmann::json& event) {
            const int id = event.at("type") == rc::msg::kKey ? event.at("vk").get<int>()
                                                             : 1000 + event.at("button").get<int>();
            events.push_back(event.at("down").get<bool>() ? id : -id);
        };
        auto expect = [&](std::vector<int> sequence) {
            if (events != sequence) throw std::runtime_error("unexpected desktop click sequence");
            events.clear();
        };
        auto press = [&](const char* act) {
            Key key;
            key.act = act;
            kb.m_items.push_back({key});
            kb.m_now += 0.1f;
            kb.Pressed(0, int(kb.m_items.size()) - 1, kb.m_now);
        };
        auto lift = [&] { kb.Release(0, kb.m_now); };
        auto tap = [&](const char* act) { press(act); lift(); };
        auto click = [&] {
            buttons.Press(0, kb.TakeClickModifiers(), send);
            buttons.Release(0, send);
        };

        click();
        tap("shift");
        click();
        click();
        expect({1000, -1000, 16, 1000, -1000, -16, 1000, -1000});

        tap("ctrl");
        tap("shift");
        buttons.Press(0, kb.TakeClickModifiers(), send);
        expect({17, 16, 1000});  // still down while dragging
        kb.SetVisible(false);
        buttons.ReleaseAll(send);  // tracking lost
        buttons.ReleaseAll(send);
        expect({-1000, -16, -17});
        kb.SetVisible(true);
        click();
        expect({1000, -1000});

        tap("ctrl");
        tap("ctrl");  // locked across clicks
        click();
        click();
        tap("ctrl");
        click();
        expect({17, 1000, -1000, -17, 17, 1000, -1000, -17, 1000, -1000});

        for (const char* act : {"ctrl", "shift"}) {
            press(act);  // the other controller takes some time to aim
            kb.m_now += 1;
            kb.Timers(kb.m_now);
            click();
            click();
            lift();
            click();
            const int vk = act[0] == 'c' ? 17 : 16;
            expect({vk, 1000, -1000, -vk, vk, 1000, -1000, -vk, 1000, -1000});
            if (kb.m_st.caps) throw std::runtime_error("held Shift click enabled Caps Lock");
        }
        tap("caps");
        click();
        expect({1000, -1000});
        tap("caps");
        tap("alt-mod");
        kb.SetVisible(false);
        click();
        expect({1000, -1000});
        kb.SetVisible(true);
        buttons.Press(1, kb.TakeClickModifiers(), send);
        buttons.Press(2, kb.TakeClickModifiers(), send);
        buttons.Release(1, send);
        buttons.Release(2, send);
        expect({18, 1001, 1002, -1001, -1002, -18});
    }

    static void WindowsShortcuts(const char* language, const char* layout, const char* bottom) {
        Keyboard kb;
        kb.Conf().sound = "off";
        kb.Conf().lang = language;
        kb.Conf().layout = layout;
        kb.Conf().bottom = bottom;
        kb.ConfChanged();
        Window window;
        kb.Size(window);
        std::vector<int> keys;
        kb.m_out.key = [&](uint16_t vk, bool down) { keys.push_back(down ? vk : -int(vk)); };
        kb.m_out.text = [](const std::string&, bool) { throw std::runtime_error("shortcut sent text"); };
        auto expect = [&](std::vector<int> sequence) {
            if (keys != sequence) throw std::runtime_error("unexpected Windows shortcut sequence");
            keys.clear();
        };
        auto press = [&](int hand, const char* name) {
            for (int i = 0; i < int(kb.m_items.size()); ++i) {
                const auto& key = kb.m_items[i].k;
                if (key.label == name || key.ch == name || key.act == name) {
                    kb.m_now += 0.1f;
                    kb.Pressed(hand, i, kb.m_now);
                    return;
                }
            }
            throw std::runtime_error(std::string("missing keyboard key: ") + name);
        };
        auto tap = [&](const char* name) { press(0, name); kb.Release(0, kb.m_now); };
        constexpr int win = 0x5B, shift = 0x10;
        tap("Win");
        tap("Shift");
        expect({});  // no standalone Win before the shortcut
        tap("s");
        tap("s");
        expect({win, shift, 'S', -'S', -shift, -win, 'S', -'S'});

        press(1, "Win");
        tap("Shift");
        tap("s");
        tap("d");
        kb.Release(1, kb.m_now);
        tap("d");
        expect({win, shift, 'S', -'S', -shift, -win, win, 'D', -'D', -win, 'D', -'D'});

        tap("Win");
        press(1, "Shift");
        kb.Timers(kb.m_now += 1);  // aiming with the other hand must not enable Caps Lock
        press(0, "s");
        kb.Timers(kb.m_now += 1);  // no bare S from key repeat
        kb.Release(0, kb.m_now);
        kb.Release(1, kb.m_now);
        expect({win, shift, 'S', -'S', -shift, -win});

        tap("Win");
        tap("Win");  // double tap locks Win like Ctrl
        tap("d");
        tap("d");
        tap("Win");
        tap("d");
        expect({win, 'D', -'D', -win, win, 'D', -'D', -win, 'D', -'D'});
        tap("Win");
        tap("Tab");
        expect({win, 9, -9, -win});
        tap("Start");
        expect({win, -win});

        constexpr int home = 0x24, left = 0x25;
        for (bool fnFirst : {true, false}) {
            tap(fnFirst ? "Fn" : "Win");
            tap(fnFirst ? "Win" : "Fn");
            tap("left");
            tap("left");  // both modifiers were consumed by the first arrow
            expect({win, home, -home, -win, left, -left});
        }
    }

    static void Run(const std::string& language, bool legacySetting) {
        Keyboard kb;
        std::vector<int> keys;
        std::vector<std::pair<std::string, bool>> text;
        kb.m_out.key = [&](uint16_t vk, bool down) { keys.push_back(down ? vk : -int(vk)); };
        kb.m_out.text = [&](const std::string& s, bool asKey) { text.emplace_back(s, asKey); };
        kb.Conf().FromJson({{"lang", language}, {"pcIme", legacySetting}, {"sound", "off"}});
        kb.ConfChanged();
        if (kb.Conf().ToJson().contains("pcIme") || kb.m_st.lang != language)
            throw std::runtime_error("legacy keyboard settings");

        auto letter = [&](const char* c) { Key k; k.ch = c; kb.Press(k); };
        auto action = [&](const char* a) { Key k; k.act = a; kb.Press(k); };
        auto symbol = [&](const char* c) { Key k; k.ins = c; kb.Press(k); };
        letter("k");
        kb.m_now += 2;  // pause long enough to trigger the old IME reassertion
        letter("a");
        letter("n");
        action("space");
        action("enter");
        action("back");
        symbol(",");
        symbol(".");
        symbol("-");
        symbol("?");
        action("shift");
        letter("a");
        action("ctrl");
        letter("c");
        action("lang:en-US");
        letter("a");
        if (keys != std::vector<int>{'K', -'K', 'A', -'A', 'N', -'N', 32, -32, 13, -13, 8, -8,
                                    0xBC, -0xBC, 0xBE, -0xBE, 0xBD, -0xBD, 16, 0xBF, -0xBF, -16,
                                    16, 'A', -'A', -16, 17, 'C', -'C', -17, 'A', -'A'} || !text.empty())
            throw std::runtime_error("unexpected composition, IME toggle or modifier sequence");

        keys.clear();
        Key k;
        k.ch = "a";
        kb.m_items.push_back({k});
        kb.Pressed(0, 0, 3);
        kb.Timers(3.6f);
        kb.Release(0, 3.7f);
        if (keys != std::vector<int>{'A', -'A', 'A', -'A'}) throw std::runtime_error("repeat bypassed IME");
        symbol("[");
        symbol("あ");
        symbol("😀");
        if (text != std::vector<std::pair<std::string, bool>>{{"[", true}, {"あ", false}, {"😀", false}})
            throw std::runtime_error("layout-dependent symbols and committed text");
    }
};

}  // namespace rv::kb

int main() {
    if (!rv::kb::Data::Get().Load(rv::Assets{})) return 1;
    rv::kb::KeyboardInputTest::Placement();
    rv::kb::KeyboardInputTest::Clicks();
    for (auto language : {"ja-JP-r", "en-US"}) {
        rv::kb::KeyboardInputTest::WindowsShortcuts(language, "full", "default");
        rv::kb::KeyboardInputTest::WindowsShortcuts(language, "full", "laptop");
        rv::kb::KeyboardInputTest::WindowsShortcuts(language, "advanced", "default");
        for (bool legacySetting : {false, true}) rv::kb::KeyboardInputTest::Run(language, legacySetting);
    }
}
