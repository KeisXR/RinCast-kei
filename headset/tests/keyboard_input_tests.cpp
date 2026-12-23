#include <fstream>
#include <stdexcept>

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
    for (auto language : {"ja-JP-r", "en-US"})
        for (bool legacySetting : {false, true}) rv::kb::KeyboardInputTest::Run(language, legacySetting);
}
