// The headset's windows: the main panel (computers, games, settings), dock, keyboard,
// statistics, notices, the VR launch panel and the in-VR overlay.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "../gfx/sky.h"
#include "media/music_tracks.h"
#include "../platform/jni_bridge.h"
#ifdef __ANDROID__
#endif
#include "app.h"
#include "multi_host.h"
#include "rc/project.h"
#include "refresh_rates.h"
#include "shortcuts.h"
#include "strings.h"

namespace rv::screens {

using namespace theme;

namespace {

App* g_app = nullptr;

constexpr const char* kVersion = RINCAST_VERSION_STRING;

// ---- shared drawing helpers -------------------------------------------------

void Background(Ui& ui, const Rect& r) { ui.R().RectBorder(r.Inset(1), kPanel, kPanelRadius, kPanelBorder, 2.f); }

// Brand mark: ring, core and the broadcast arc.
void Logo(Ui& ui, float cx, float cy, float s) {
    UiRenderer& R = ui.R();
    R.Arc(cx, cy, s * 0.30f, s * 0.085f, 0.f, 6.2832f, kAccent);
    R.Circle(cx, cy, s * 0.095f, kAccent);
    R.Arc(cx, cy, s * 0.43f, s * 0.07f, -1.35f, 1.13f, kAccent);
}

std::string FormatMs(double v) {
    char b[32];
    snprintf(b, sizeof(b), v >= 10 ? "%.0f" : "%.1f", v);
    return b;
}

std::string Percent(float v) { return std::to_string(int(std::round(v * 100))) + "%"; }

std::string PixelSize(int w, int h) { return std::to_string(w) + " × " + std::to_string(h); }

// Height of wrapped text, without drawing it.
float WrapHeight(Ui& ui, const std::string& text, float w, float size, float lineHeight) {
    return ui.R().WrapText(text, {0, 0, w, 0}, size, Color(0, 0, 0, 0), Face::Medium, lineHeight);
}

// A button as wide as its label needs.
float ButtonWidth(Ui& ui, const std::string& label) { return std::max(150.f, ui.R().Measure(label, 21, Face::SemiBold) + 56); }

// Lays out buttons from the left, on one line.
struct ButtonRow {
    float x, y;
    bool Add(Ui& ui, const char* id, const std::string& label, ButtonStyle style = ButtonStyle::Secondary, bool enabled = true) {
        const float w = ButtonWidth(ui, label);
        const bool clicked = ui.Button(id, {x, y, w, 54}, label, nullptr, style, enabled);
        x += w + 10;
        return clicked;
    }
};

// A column of settings, laid out from the top down.
struct Column {
    float x, y, w;
    bool started = false;
};

// Starts a group of settings.
void Section(Ui& ui, Column& c, const std::string& text) {
    if (c.started) c.y += 24;
    c.started = true;
    ui.R().Text(text, c.x, c.y, 28, kText, Face::SemiBold);
    c.y += 46;
}

// Names the control under it.
void Label(Ui& ui, Column& c, const std::string& text) {
    ui.R().Text(text, c.x, c.y, 21, kMuted, Face::Medium);
    c.y += 30;
}

// hint only where the name can't say it: a cost, or something it turns off.
bool CheckRow(Ui& ui, Column& c, const char* id, const std::string& label, bool& value, const std::string& hint = {}, bool enabled = true) {
    const float textW = c.w - 44;
    const float hintH = hint.empty() ? 0 : WrapHeight(ui, hint, textW, 20, 26) + 4;
    ui.NextLabel(hint.empty() ? label : label + ", " + hint);
    // The box lines up with the text above it; the hover area reaches a little past it.
    const bool changed = ui.Check(id, {c.x - 8, c.y, c.w + 8, 48 + hintH}, label, value, enabled);
    if (!hint.empty()) ui.R().WrapText(hint, {c.x + 44, c.y + 42, textW, hintH}, 20, kMuted, Face::Medium, 26);
    c.y += 50 + hintH;
    return changed;
}

// Options in a tidy grid, for when they don't fit on one line.
bool RadioGrid(Ui& ui, Column& c, const char* id, const std::string& name, const std::vector<std::string>& options, int& selected, int cols) {
    bool changed = false;
    const float w = c.w / cols;
    for (size_t i = 0; i < options.size(); i++) {
        const std::string cid = std::string(id) + "#" + std::to_string(i);
        ui.NextLabel(name);
        if (ui.Radio(cid.c_str(), {c.x - 8 + (i % cols) * w, c.y + (i / cols) * 46, w - 8, 46}, options[i], selected == int(i))) {
            selected = int(i);
            changed = true;
        }
    }
    c.y += ((options.size() + cols - 1) / cols) * 46 + 6;
    return changed;
}

// Options side by side, wrapping to the next line.
bool RadioLine(Ui& ui, Column& c, const char* id, const std::string& name, const std::vector<std::string>& options, int& selected) {
    bool changed = false;
    float x = c.x;
    for (size_t i = 0; i < options.size(); i++) {
        const float w = 50 + ui.R().Measure(options[i], 21, Face::Medium) + 28;
        if (x + w - 28 > c.x + c.w) {
            x = c.x;
            c.y += 48;
        }
        const std::string cid = std::string(id) + "#" + std::to_string(i);
        ui.NextLabel(name);
        if (ui.Radio(cid.c_str(), {x - 8, c.y, w - 20, 46}, options[i], selected == int(i))) {
            selected = int(i);
            changed = true;
        }
        x += w;
    }
    c.y += 52;
    return changed;
}

bool BarRow(Ui& ui, Column& c, const char* id, const std::string& name, float& value, float min, float max, float step, const std::string& text, bool enabled = true, float mark = -1) {
    ui.R().Text(name, c.x, c.y, 21, kMuted, Face::Medium);
    ui.R().Text(text, c.x + c.w, c.y, 21, enabled ? kText : kMuted, Face::SemiBold, Align::Right);
    ui.NextLabel(name);
    const bool changed = ui.Bar(id, {c.x, c.y + 22, c.w, 50}, value, min, max, step, text, enabled, mark);
    c.y += 84;
    return changed;
}

// A pair of lines: a small label over its value.
void Stat(Ui& ui, float x, float y, const std::string& label, const std::string& value, Align align = Align::Left, bool poor = false) {
    ui.R().Text(label, x, y, 20, kMuted, Face::Medium, align);
    ui.R().Text(value, x, y + 26, 21, poor ? kWarn : kText, Face::SemiBold, align);
}

// The same lines the PC draws.
bool PoorLatency(const App::Stats& s) { return s.latencyMs >= 80; }
bool PoorFrameRate(const App::Stats& s, float wanted) { return s.fps > 0 && wanted > 0 && s.fps < wanted * 0.9f; }

// ---- Pages of the main panel ----------------------------------------------------

enum Page { kComputers, kGames, kVrGames, kDesktop, kEnvironment, kGeneral, kAccount, kHelp, kPageCount };

int g_page = kComputers;

bool Connected(App& app) { return app.CurrentMode() == Mode::Desktop || app.CurrentMode() == Mode::LaunchingVr || app.CurrentMode() == Mode::Vr; }

void ShowPage(App& app, int page) {
    if (page == kGames && Connected(app)) app.RequestGames();
    g_page = page;
}

struct PcEntry {
    std::string id;
    std::string name;
    std::string detail;
    bool lan = false;
    bool online = false;
    bool busy = false;
    bool isMac = false;
    DiscoveredPc lanInfo;
    CloudPc cloudInfo;
};

static const char* HostIcon(HostOs os) { return os == HostOs::MacOS ? "laptop_windows" : "desktop_windows"; }

static std::vector<PcEntry> BuildHostEntries(App& app, bool skipConnected) {
    std::vector<PcEntry> entries;
    for (const auto& pc : app.Lan().List()) {
        if (skipConnected && app.IsHostConnectedOrConnecting(pc.serverId)) continue;
        PcEntry e;
        e.id = pc.serverId;
        e.name = pc.name;
        e.lan = true;
        e.online = true;
        e.busy = pc.busy;
        e.isMac = DetectHostOs(pc.os) == HostOs::MacOS;
        e.detail = pc.viaUsb ? Tr("pcDetail.usb") : pc.viaVpn ? Tr("pcDetail.vpn") : Tr("pcDetail.lan");
        e.lanInfo = pc;
        entries.push_back(std::move(e));
    }
    for (const auto& pc : app.Account().Pcs()) {
        if (skipConnected && app.IsHostConnectedOrConnecting(pc.id)) continue;
        bool dup = false;
        for (const auto& e : entries)
            if (e.id == pc.id) dup = true;
        if (dup) continue;
        PcEntry e;
        e.id = pc.id;
        e.name = pc.name;
        e.online = pc.online;
        e.busy = pc.busy;
        e.detail = pc.online ? Tr("pcDetail.remote") : Tr("pcDetail.offlineHint");
        e.cloudInfo = pc;
        entries.push_back(std::move(e));
    }
    return entries;
}

// One line of big type, then what to do about it, at the top left of the page. Returns where
// the page can go on.
float Message(Ui& ui, const Rect& b, const std::string& title, const std::string& text = {}, const Color& titleColor = kText, bool busy = false) {
    UiRenderer& R = ui.R();
    const float top = b.y;
    R.Text(title, b.x, top, 28, titleColor, Face::SemiBold);
    if (busy) ui.Spinner(b.x + R.Measure(title, 28, Face::SemiBold) + 34, top + 16, 16, kText);
    float y = top + 48;
    // A line is kept for the text either way, so a button below doesn't move when it changes.
    y += text.empty() ? 30 : R.WrapText(text, {b.x, y, std::min(b.w, 800.f), 200}, 21, kMuted, Face::Medium, 30);
    return y + 20;
}

// One computer in a list: every state uses the same positions, so nothing jumps between them.
constexpr float kPcRowH = 104;
Rect PcAction(const Rect& row, float w = 170) { return {row.Right() - 8 - w, row.y + 25, w, 54}; }

void PcText(Ui& ui, const Rect& row, const char* icon, const std::string& name, const std::string& detail, const Color& detailColor, bool enabled = true) {
    UiRenderer& R = ui.R();
    R.Icon(icon, row.x + 30, row.y + kPcRowH / 2, 56, enabled ? kText : kFaint);
    R.TextIn(name, {row.x + 76, row.y + 18, row.w - 300, 36}, 26, enabled ? kText : kMuted, Face::SemiBold);
    R.TextIn(detail, {row.x + 76, row.y + 56, row.w - 300, 30}, 21, detailColor);
}

float g_disconnectArmed = -100;

void PageComputers(Ui& ui, const Rect& body) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    const auto state = app.Account().State();
    const auto clientState = app.Client().GetState();

    // ---- connected ----
    if (Connected(app)) {
        static float lastConnectedH = 600.f;
        const float scroll =
            ui.BeginScroll("pcs-connected", {body.x - 12, body.y - 10, body.w + 24, body.h + 16}, lastConnectedH);
        const float startY = body.y - scroll;
        const Rect row{body.x - 8, startY - 8, body.w + 16, kPcRowH};
        const bool slowLink = PoorLatency(app.CurrentStats());
        PcText(ui, row, HostIcon(app.HostOsOf(kPrimaryHost)), app.Client().ServerName(),
               slowLink ? (app.Client().IsVpn() ? Tr("net.slowVpn") : app.Client().IsRemote() ? Tr("net.slowInternet") : Tr("net.slowLocal"))
                        : app.Client().IsVpn() ? Tr("net.throughVpn") : app.Client().IsRemote() ? Tr("net.overInternet") : Tr("net.connected"),
               slowLink ? kWarn : kGood);
        const bool armed = ui.Time() - g_disconnectArmed < 4.f;
        if (ui.Button("pc-disconnect", PcAction(row, armed ? 320 : 170), armed ? Tr("btn.disconnectAgain") : Tr("btn.disconnect"), nullptr, armed ? ButtonStyle::Danger : ButtonStyle::Secondary)) {
            if (armed) app.Disconnect();
            else g_disconnectArmed = ui.Time();
        }
        ButtonRow b{body.x, row.Bottom() + 16};
        if (b.Add(ui, "pc-games", Tr("btn.chooseGame"), ButtonStyle::Primary)) ShowPage(app, kGames);
        if (b.Add(ui, "pc-steamvr", app.VrRunning() ? Tr("btn.backToVr") : Tr("btn.startSteamvr"))) app.LaunchSteamVr();
        const auto st = app.CurrentStats();
        Column c{body.x, row.Bottom() + 100, body.w};
        c.started = true;
        struct Line {
            const char* name;
            std::string value;
        };
        const Line lines[] = {{Tr("stat.network"), st.rttMs > 0 ? Trf("unit.roundTrip", {{"ms", FormatMs(st.rttMs)}}) : "–"},
                              {Tr("stat.decoding"), st.decodeMs > 0 ? FormatMs(st.decodeMs) + " ms" : "–"},
                              {Tr("stat.video"), st.codec.empty() ? "–" : st.codec + ", " + PixelSize(st.width, st.height)}};
        for (const Line& l : lines) {
            ui.Divider(c.x, c.y, c.w);
            R.Text(l.name, c.x, c.y + 12, 21, kMuted);
            R.Text(l.value, c.x + 200, c.y + 12, 21, kText, Face::Medium);
            c.y += 52;
        }
        ui.Divider(c.x, c.y, c.w);

        Section(ui, c, Tr("computers.subScreens"));
        const auto hosts = app.ConnectedHosts();
        bool anyCompanion = false;
        for (const auto& h : hosts) {
            if (h.hostIndex == kPrimaryHost) continue;
            anyCompanion = true;
            const Rect subRow{body.x - 8, c.y, body.w + 16, kPcRowH};
            const bool isConnected = h.state == StreamClient::State::Connected;
            const std::string detail = isConnected ? Tr("net.connected")
                                     : !h.problem.empty() ? h.problem
                                     : !h.statusText.empty() ? h.statusText : "…";
            const Color detailCol = isConnected ? kGood : !h.problem.empty() ? kWarn : kMuted;
            PcText(ui, subRow, HostIcon(h.os), h.name, detail, detailCol);
            const std::string btnId = "sub-disc#" + std::to_string(h.hostIndex);
            if (ui.Button(btnId.c_str(), PcAction(subRow, 170), Tr("computers.disconnectSub")))
                app.DisconnectCompanion(h.hostIndex, true);
            c.y += kPcRowH + 8;
        }
        const auto candidates = hosts.size() <= size_t(kMaxCompanions) ? BuildHostEntries(app, true) : std::vector<PcEntry>{};
        for (const auto& e : candidates) {
            const Rect candRow{body.x - 8, c.y, body.w + 16, kPcRowH};
            const std::string detail = e.busy ? Tr("pcDetail.busy") : e.detail;
            PcText(ui, candRow, e.isMac ? "laptop_windows" : "desktop_windows", e.name, detail,
                   e.busy ? kWarn : kMuted, e.online);
            const std::string btnId = "sub-add#" + e.id;
            const float bw = std::max(180.f, ButtonWidth(ui, Tr("computers.addScreen")));
            if (e.online) {
                if (ui.Button(btnId.c_str(), PcAction(candRow, bw), Tr("computers.addScreen"), "add",
                              ButtonStyle::Primary, !e.busy)) {
                    if (e.lan) app.ConnectCompanionLan(e.lanInfo);
                    else app.ConnectCompanionCloud(e.cloudInfo);
                }
            } else {
                R.TextIn(Tr("pcDetail.offline"), PcAction(candRow, bw), 21, kMuted, Face::SemiBold, Align::Right);
            }
            c.y += kPcRowH + 8;
        }
        if (!anyCompanion && candidates.empty()) {
            const float hh = R.WrapText(Tr("computers.noSubScreens"), {c.x, c.y, c.w, 120}, 20, kMuted, Face::Medium, 28);
            c.y += hh + 14;
        }
        c.y += 8;
        ui.Divider(c.x, c.y, c.w);
        c.y += 18;
        bool autoSub = app.Settings().autoReconnectCompanions;
        if (CheckRow(ui, c, "auto-sub", Tr("computers.autoReconnectSubs"), autoSub, Tr("computers.autoReconnectSubsHint"))) {
            app.Settings().autoReconnectCompanions = autoSub;
            app.SaveSettings();
        }
        bool clipSync = app.Settings().clipboardSync;
        if (CheckRow(ui, c, "clip-sync", Tr("computers.clipboardSync"), clipSync, Tr("computers.clipboardSyncHint"))) {
            app.Settings().clipboardSync = clipSync;
            app.SaveSettings();
        }
        ui.EndScroll();
        lastConnectedH = std::max(0.f, c.y - startY + 16.f);
        return;
    }

    // ---- connecting / approval ----
    if (app.CurrentMode() == Mode::Connecting || app.Reconnecting()) {
        const bool approval = clientState == StreamClient::State::WaitingApproval;
        const std::string title = approval ? Tr("computers.waitingPc")
                                  : app.Reconnecting() ? Tr("computers.reconnecting")
                                                       : Trf("computers.connectingTo", {{"name", app.Client().ServerName()}});
        const std::string text = approval ? Tr("computers.approvalHint")
                                 : app.Reconnecting() ? Tr("computers.reconnectingText")
                                                      : app.Client().StatusText();
        const float y = Message(ui, body, title, text, kText, true);
        ButtonRow b{body.x, y};
        if (b.Add(ui, "cancel", Tr("btn.cancel"))) {
            app.DismissProblem();
            app.Disconnect();
        }
        return;
    }

    Rect list = body;
    // What went wrong with the last connection stays until it's dealt with.
    if (!app.ConnectionProblem().empty()) {
        R.Text(Tr("computers.couldntConnect"), body.x, body.y, 28, kDanger, Face::SemiBold);
        const float h = R.WrapText(app.ConnectionProblem(), {body.x, body.y + 44, body.w - 330, 60}, 21, kText, Face::Medium, 28);
        const float right = body.Right();
        if (ui.Button("dismiss", {right - 130, body.y + 6, 130, 54}, Tr("btn.dismiss"))) app.DismissProblem();
        if (app.CanRetry() && ui.Button("retry", {right - 130 - 10 - 160, body.y + 6, 160, 54}, Tr("btn.tryAgain"), nullptr, ButtonStyle::Primary)) app.RetryConnection();
        const float used = std::max(70.f, 44 + h) + 28;
        ui.Divider(body.x, body.y + used - 14, body.w);
        list.y += used;
        list.h -= used;
    }

    // ---- PC list ----
    std::vector<PcEntry> entries = BuildHostEntries(app, false);

    const float searching = app.TimeOnHomeWithoutPcs(entries.empty());
    static bool enteringAddress = false, addressValid = true;
    static std::string address;
    static std::string lookingAt;
    static float lookingSince = 0;
    static size_t entriesWhenLooking = 0;
    auto openAddress = [&] {
        enteringAddress = true;
        addressValid = true;
        address = app.Settings().manualPc;
    };
    if (enteringAddress) {
        // Number pad for networks that block discovery (guest Wi-Fi, some mesh systems).
        const float y = Message(ui, list, Tr("computers.enterAddressTitle"), Tr("computers.enterAddressText"));
        const float kw = 124, kh = 56, padW = 3 * kw + 16;
        const Rect field{list.x, y, padW, 58};
        R.RectBorder(field, Color(0, 0, 0, 1), kRadius, kEdge, 2.f);
        R.TextIn(address.empty() ? " " : address, field.Inset(16, 0), 28, kText, Face::SemiBold);
        static const char* keys[4][3] = {{"1", "2", "3"}, {"4", "5", "6"}, {"7", "8", "9"}, {".", "0", "<"}};
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 3; col++) {
                const std::string k = keys[row][col];
                const Rect kr{list.x + col * (kw + 8), y + 68 + row * (kh + 6), kw, kh};
                const std::string id = "pad-" + k;
                const bool back = k == "<";
                if (back) ui.NextLabel(Tr("a11y.backspace"));
                if (ui.Button(id.c_str(), kr, back ? "" : k, back ? "backspace" : nullptr, ButtonStyle::Secondary, true, 30)) {
                    if (back) { if (!address.empty()) address.pop_back(); }
                    else if (address.size() < 15) address += k;
                }
            }
        }
        // The actions stay beside the pad, where they fit whatever came above it.
        const float ax = list.x + padW + 24;
        if (ui.Button("pad-ok", {ax, y, 240, 58}, Tr("btn.lookForPc"), nullptr, ButtonStyle::Primary, !address.empty())) {
            // Four numbers from 0 to 255; anything else can't be a PC on this network.
            int a = -1, b = -1, c = -1, d = -1;
            char rest = 0;
            const int parts = std::sscanf(address.c_str(), "%d.%d.%d.%d%c", &a, &b, &c, &d, &rest);
            addressValid = parts == 4 && a >= 0 && a <= 255 && b >= 0 && b <= 255 && c >= 0 && c <= 255 && d >= 0 && d <= 255;
            if (addressValid) {
                app.SetManualPc(address);
                enteringAddress = false;
                lookingAt = address;
                lookingSince = app.Time();
                entriesWhenLooking = entries.size();
            }
        }
        if (ui.Button("pad-cancel", {ax, y + 68, 240, 56}, Tr("btn.cancel"))) {
            enteringAddress = false;
            addressValid = true;
        }
        if (!addressValid) R.WrapText(Tr("computers.badAddress"), {ax, y + 140, list.Right() - ax, 90}, 20, kWarn, Face::Medium, 27);
        return;
    }
    if (entries.empty() && !lookingAt.empty()) {
        if (app.Time() - lookingSince < 8.f) {
            Message(ui, list, Trf("computers.lookingAt", {{"address", lookingAt}}), {}, kText, true);
        } else {
            const float y = Message(ui, list, Trf("computers.noAnswer", {{"address", lookingAt}}), Tr("computers.noAnswerHint"), kWarn);
            ButtonRow b{list.x, y};
            if (b.Add(ui, "manual-again", Tr("btn.changeAddress"))) {
                openAddress();
                lookingAt.clear();
            }
            if (b.Add(ui, "manual-done", Tr("btn.back"))) lookingAt.clear();
        }
        return;
    }
    if (entries.size() > entriesWhenLooking) lookingAt.clear();  // it turned up
    if (entries.empty()) {
        float y;
        if (searching > 15.f) {
            y = Message(ui, list, Tr("computers.stillLooking"), {}, kText, true) - 12;
            const std::string getIt = Trf("computers.getIt", {{"site", rc::kDownloadSite}});
            const std::string checks[] = {getIt, Tr("computers.check1"), Tr("computers.check2")};
            for (int i = 0; i < 3; i++) {
                R.Text(std::to_string(i + 1), list.x, y, 21, kText, Face::SemiBold);
                y += R.WrapText(checks[i], {list.x + 34, y, std::min(list.w - 34, 660.f), 90}, 21, kMuted, Face::Medium, 30) + 12;
            }
            y += 10;
        } else {
            y = Message(ui, list, Tr("computers.looking"), Tr("computers.lookingHint"), kText, true);
        }
        ButtonRow b{list.x, y};
        if (b.Add(ui, "manual", Tr("btn.enterAddress"))) openAddress();
        if (state != Cloud::SignInState::SignedIn && b.Add(ui, "signin-empty", Tr("btn.signinOtherNetworks"))) ShowPage(app, kAccount);
        return;
    }

    // The address someone typed gets its answer here, above what's already listed.
    if (!lookingAt.empty()) {
        const bool still = app.Time() - lookingSince < 8.f;
        const std::string lookTitle = still ? Trf("computers.lookingAt", {{"address", lookingAt}})
                                            : Trf("computers.noAnswer", {{"address", lookingAt}});
        R.TextIn(lookTitle, {list.x, list.y, list.w - 330, 54}, 22, still ? kText : kWarn, Face::SemiBold);
        if (still) {
            ui.Spinner(list.x + R.Measure(lookTitle, 22, Face::SemiBold) + 30, list.y + 27, 13, kText);
        } else {
            if (ui.Button("look-again", {list.Right() - 240, list.y, 180 + 60, 54}, Tr("btn.changeAddress"))) {
                openAddress();
                lookingAt.clear();
            }
        }
        ui.Divider(list.x, list.y + 66, list.w);
        list.y += 80;
        list.h -= 80;
    }
    // The one you'd most likely want stands out: the last one used, or else the first free one.
    std::string likeliest;
    for (const auto& e : entries) {
        if (!e.online || e.busy) continue;
        if (likeliest.empty() || e.id == app.Settings().lastPc) likeliest = e.id;
    }
    auto connect = [&](const PcEntry& e) {
        if (e.lan) app.ConnectLan(e.lanInfo);
        else app.ConnectCloud(e.cloudInfo);
    };
    // Auto connect happens once, when RinCast opens: never after you've disconnected yourself.
    static bool triedAutoConnect = false;
    if (!triedAutoConnect && app.Settings().autoConnect && app.ConnectionProblem().empty()) {
        for (const auto& e : entries) {
            if (e.id != app.Settings().lastPc || !e.online || e.busy) continue;
            triedAutoConnect = true;
            connect(e);
            return;
        }
    }
    // Someone's using a PC: connecting ends their session, so it takes a second press.
    static std::string takeOverId;
    static float takeOverAt = -100;
    const float scroll = ui.BeginScroll("pcs", {list.x - 8, list.y - 8, list.w + 16, list.h + 8 - 70}, entries.size() * (kPcRowH + 8));
    float y = list.y - 8 - scroll;
    for (const auto& e : entries) {
        const Rect row{list.x - 8, y, list.w + 16, kPcRowH};
        const std::string id = "pc-" + e.id;
        const bool armed = e.busy && takeOverId == e.id && ui.Time() - takeOverAt < 4.f;
        const std::string detail = e.busy ? Tr("pcDetail.busy") : e.detail;
        ui.NextLabel(e.name + ", " + detail);
        if (ui.Hit(id.c_str(), row, e.online)) {
            if (e.busy && !armed) {
                takeOverId = e.id;
                takeOverAt = ui.Time();
            } else {
                connect(e);
            }
        }
        ui.HoverFill(row, ui.IsHot(id.c_str()) ? 1.f : 0.f);
        PcText(ui, row, e.isMac ? "laptop_windows" : "desktop_windows", e.name, detail, e.busy ? kWarn : kMuted, e.online);
        // Looks like a button; the whole row takes the click, which is easier to hit.
        const Rect action = PcAction(row, armed ? 220 : 170);
        if (e.online) {
            // While Tr("btn.tryAgain") is on show, that's the main action.
            const bool primary = !armed && e.id == likeliest && app.ConnectionProblem().empty();
            const Color fill = armed ? kDangerFill : primary ? kAccent : kControl;
            R.RectFill(action, fill, kRadius);
            R.TextIn(armed ? Tr("btn.pressTakeOver") : e.busy ? Tr("btn.takeOver") : Tr("btn.connect"), action, 21, primary ? kOnAccent : kText, Face::SemiBold, Align::Center);
        } else {
            R.TextIn(Tr("pcDetail.offline"), action, 21, kMuted, Face::SemiBold, Align::Right);
        }
        y += kPcRowH + 8;
    }
    ui.EndScroll();
    // A network that blocks discovery can hide the one you're after.
    ButtonRow more{list.x, list.Bottom() - 54};
    if (more.Add(ui, "manual", Tr("btn.enterAddress"))) openAddress();
}

// Up to two lines, then an ellipsis.
void TwoLines(Ui& ui, const std::string& text, const Rect& r, float size, float lineHeight) {
    UiRenderer& R = ui.R();
    if (R.Measure(text, size, Face::SemiBold) <= r.w) {
        R.Text(text, r.x, r.y, size, kText, Face::SemiBold);
        return;
    }
    size_t cut = 0;
    for (size_t i = text.find(' '); i != std::string::npos; i = text.find(' ', i + 1)) {
        if (R.Measure(text.substr(0, i), size, Face::SemiBold) > r.w) break;
        cut = i;
    }
    if (cut == 0) {
        R.Text(R.Ellipsize(text, r.w, size, Face::SemiBold), r.x, r.y, size, kText, Face::SemiBold);
        return;
    }
    R.Text(text.substr(0, cut), r.x, r.y, size, kText, Face::SemiBold);
    R.Text(R.Ellipsize(text.substr(cut + 1), r.w, size, Face::SemiBold), r.x, r.y + lineHeight, size, kText, Face::SemiBold);
}

void PageGames(Ui& ui, const Rect& body) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    if (!Connected(app)) {
        const float y = Message(ui, body, Tr("games.connectFirst"), Tr("games.connectFirstHint"));
        ButtonRow b{body.x, y};
        if (b.Add(ui, "to-computers", Tr("btn.choosePc"), ButtonStyle::Primary)) ShowPage(app, kComputers);
        return;
    }
    auto& games = app.Games();
    if (games.empty() && !app.GamesAnswered() && app.GamesRequestedAgo() >= 5.f) {
        const float y = Message(ui, body, Tr("games.noAnswer"), Tr("games.noAnswerHint"), kWarn);
        ButtonRow b{body.x, y};
        if (b.Add(ui, "refresh", Tr("btn.tryAgain"), ButtonStyle::Primary)) app.RequestGames();
        return;
    }
    if (games.empty() && !app.GamesAnswered()) {
        Message(ui, body, Tr("games.looking"), {}, kText, true);
        return;
    }
    if (games.empty()) {
        const float y = Message(ui, body, Tr("games.none"), Tr("games.noneHint"));
        ButtonRow b{body.x, y};
        if (b.Add(ui, "refresh", Tr("btn.lookAgain"))) app.RequestGames();
        return;
    }
    const int cols = 5;
    const float gap = 16;
    const float cardW = (body.w - gap * (cols - 1)) / cols;
    const float cardH = cardW * 1.5f + 66;
    const int rows = int((games.size() + cols - 1) / cols);
    const float scroll = ui.BeginScroll("games", {body.x - 6, body.y, body.w + 16, body.h}, rows * (cardH + gap));
    for (size_t i = 0; i < games.size(); i++) {
        GameInfo& g = games[i];
        const Rect card{body.x + (i % cols) * (cardW + gap), body.y + (i / cols) * (cardH + gap) - scroll, cardW, cardH};
        if (card.Bottom() < body.y || card.y > body.Bottom()) continue;
        app.RequestGameImage(g);
        const std::string id = "game-" + g.id;
        const Rect art{card.x, card.y, cardW, cardW * 1.5f};
        ui.NextLabel(g.name);
        if (ui.Hit(id.c_str(), card)) app.LaunchGame(g.id);
        if (g.image.id) {
            R.Image(g.image.id, art, kRadius);
        } else {
            R.RectFill(art, kControl, kRadius);
            R.Icon("sports_esports", art.x + art.w / 2, art.y + art.h / 2, 56, kFaint);
        }
        if (ui.IsHeld(id.c_str())) R.RectFill(art, Color(0, 0, 0, 0.4f), kRadius);
        ui.HoverLighten(art, ui.IsHot(id.c_str()) ? 1.f : 0.f);
        if (app.VrRunning() && app.VrStateText() == g.name) {
            const Rect tag{art.x + 8, art.y + 8, 104, 34};
            R.RectFill(tag, kAccent, kRadius);
            R.TextIn(Tr("games.running"), tag, 20, kOnAccent, Face::SemiBold, Align::Center);
        }
        TwoLines(ui, g.name, {card.x, art.Bottom() + 8, cardW, 54}, 20, 25);
    }
    ui.EndScroll();
}

bool PageVrQuality(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    bool changed = false;
    const float gap = 44, w = (body.w - gap) / 2;
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("vr-quality", body, std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, w};
    Section(ui, l, Tr("vr.imageSection"));
    // Pixels per eye, against the headset's panel. Each change restarts the stream (and may ask
    // for a SteamVR restart), so it's applied when the handle is let go.
    static float dragScale = -1;
    float scale = dragScale >= 0 ? dragScale : s.vrScale;
    uint32_t fullW = 0, fullH = 0;
    app.Device().FullResolution(app.Xr(), fullW, fullH);
    const std::string pixels = PixelSize(int(fullW * scale), int(fullH * scale));
    if (BarRow(ui, l, "resolution", Tr("vr.resolution"), scale, kMinVrScale, kMaxVrScale, 0.05f,
               s.matchSteamVr ? std::string(Tr("vr.sameAsSteamVr")) : Percent(scale) + ", " + pixels, !s.matchSteamVr, 1.f))
        dragScale = scale;
    if (dragScale >= 0 && !ui.IsHeld("resolution")) {
        s.SetVrScale(dragScale);
        dragScale = -1;
        changed = true;
    }
    changed |= CheckRow(ui, l, "match-steamvr", Tr("vr.matchSteamVr"), s.matchSteamVr, Tr("vr.matchSteamVrHint"));
    l.y += 14;
    Label(ui, l, Tr("vr.fpsLabel"));
    std::vector<std::string> rates;
    int ri = 0;
    const auto available = SelectRefreshRateOptions(app.Xr().RefreshRates(), s.refreshRate);
    for (size_t i = 0; i < available.size(); i++) {
        rates.push_back(std::to_string(int(std::round(available[i]))));
        if (std::fabs(available[i] - s.refreshRate) < 1) ri = int(i);
    }
    if (rates.size() > 1) {
        if (RadioLine(ui, l, "rate", Tr("vr.fpsA11y"), rates, ri)) {
            s.refreshRate = available[size_t(ri)];
            changed = true;
        }
    } else if (!rates.empty()) {
        ui.R().Text(rates[0] + " fps", l.x, l.y + 6, 21, kText);
        l.y += 46;
    }
    l.y += 14;
    Label(ui, l, Tr("vr.codecLabel"));
    // Not static: a static initializer would freeze the translated label in whatever
    // language was active the first time this page opened.
    const std::vector<std::string> codecs = {Tr("codec.auto"), "HEVC", "AV1", "H.264"};
    static const char* ck[] = {"auto", "hevc", "av1", "h264"};
    int ci = 0;
    for (int i = 0; i < 4; i++)
        if (s.codec == ck[i]) ci = i;
    if (RadioGrid(ui, l, "codec", Tr("vr.codecLabel"), codecs, ci, 2)) {
        s.codec = ck[ci];
        changed = true;
    }
    changed |= CheckRow(ui, l, "10bit", Tr("vr.tenBit"), s.tenBit, ci == 3 ? Tr("vr.needsHevcAv1") : "", ci != 3);
    Section(ui, l, Tr("vr.enhancements"));
    changed |= CheckRow(ui, l, "upscaling", Tr("vr.upscaling"), s.upscaling, Tr("vr.upscalingHint"));
    changed |= CheckRow(ui, l, "framegen", Tr("vr.frameGen"), s.frameGeneration, Tr("vr.frameGenHint"));

    Column c{body.x + w + gap, body.y - scroll, w};
    Section(ui, c, Tr("vr.bitrateSection"));
    static float dragBitrate = -1;
    const bool usePc = s.vrBitrateMbps == 0;
    // The PC tells what its own limit is once connected.
    const int pcLimit = app.ServerInfo().value("vrBitrateMbps", 0);
    bool followPc = usePc;
    if (CheckRow(ui, c, "bitrate-pc", Tr("vr.usePcLimit"), followPc)) {
        dragBitrate = -1;
        s.vrBitrateMbps = followPc ? 0 : pcLimit > 0 ? pcLimit : 150;
        changed = true;
    }
    if (usePc) dragBitrate = -1;
    float bitrate = (!usePc && dragBitrate >= 0) ? dragBitrate
                    : usePc                      ? float(std::max(20, pcLimit))
                                                 : float(s.vrBitrateMbps);
    const std::string bitrateText = !usePc       ? std::to_string(int(std::round(bitrate))) + " Mbps"
                                    : pcLimit > 0 ? std::to_string(pcLimit) + " Mbps"
                                                  : Tr("vr.setOnPc");
    if (BarRow(ui, c, "bitrate", Tr("vr.bitrateLabel"), bitrate, 20, 500, 20, bitrateText, !usePc))
        dragBitrate = bitrate;
    if (dragBitrate >= 0 && !ui.IsHeld("bitrate")) {
        const int committed = int(std::round(dragBitrate));
        dragBitrate = -1;
        if (!usePc && committed != s.vrBitrateMbps) {
            s.vrBitrateMbps = committed;
            changed = true;
        }
    }
    changed |= CheckRow(ui, c, "adaptive", Tr("vr.adaptive"), s.adaptiveBitrate);
    Section(ui, c, Tr("vr.tracking"));
    // The Quest can't run body and finger tracking together, so there each turns the other off.
    Headset& device = app.Device();
    const bool exclusive = device.BodyExcludesFingers();
    if (device.BodySupported(app.Xr())) {
        const std::string status = device.BodyStatus();
        const char* hint = device.BodyHint();
        if (CheckRow(ui, c, "body", Tr("vr.bodyTracking"), s.bodyTracking, !status.empty() ? status : hint ? hint : "")) {
            changed = true;
            if (s.bodyTracking && exclusive) s.fingersWithControllers = false;
        }
        if (const char* action = device.BodyAction()) {
            ButtonRow b{c.x + 44, c.y};
            if (b.Add(ui, "body-action", action)) device.RunBodyAction(app.Xr());
            c.y += 62;
        }
    }
    if (app.Input().SimultaneousSupported() &&
        CheckRow(ui, c, "fingers", Tr("vr.fingerTracking"), s.fingersWithControllers, exclusive ? Tr("vr.fingerExclusive") : "")) {
        changed = true;
        if (s.fingersWithControllers && exclusive) {
            s.bodyTracking = false;
            s.passthroughArms = false;
        }
    }
    changed |= CheckRow(ui, c, "handsgames", Tr("vr.handsInGames"), s.handsInGames, Tr("vr.handsHint"));
    if (device.FaceSupported(app.Xr()))
        changed |= CheckRow(ui, c, "face", Tr("vr.faceTracking"), s.faceTracking, device.FaceHint());
    changed |= CheckRow(ui, c, "foveated", Tr("vr.foveated"), s.gazeFoveation,
                        Tr(app.GazeSupported() ? "vr.foveatedHint" : "vr.foveatedFixedHint"));
    contentBottom = std::max(l.y, c.y) + scroll;
    ui.EndScroll();
    return changed;
}

// The keyboard's settings (BetterFrame Keyboard's, from Steam's Settings > Keyboard on the Frame).
// They apply straight away and are kept with the keyboard's own.
void KeyboardSettings(Ui& ui, Column& l, Column& c) {
    App& app = *g_app;
    kb::Keyboard& kbd = app.Kb();
    kb::Config& k = kbd.Conf();
    const kb::Data& data = kb::Data::Get();
    bool changed = false;
    Section(ui, l, Tr("kbd.section"));
    Label(ui, l, Tr("kbd.theme"));
    const auto& themes = kb::Keyboard::ThemeNames();
    std::vector<std::string> themeNames;
    int theme = 0;
    for (size_t i = 0; i < themes.size(); i++) {
        themeNames.push_back(Tr(("kbd.theme." + themes[i]).c_str()));
        if (themes[i] == k.theme) theme = int(i);
    }
    if (RadioGrid(ui, l, "kbtheme", Tr("kbd.theme"), themeNames, theme, 2)) {
        k.theme = themes[theme];
        changed = true;
    }
    l.y += 8;
    float backdrop = k.backdrop / 100.f;
    if (BarRow(ui, l, "kbbackdrop", Tr("kbd.backdrop"), backdrop, 0, 1, 0.1f, Percent(backdrop))) {
        k.backdrop = int(std::round(backdrop * 100));
        changed = true;
    }
    l.y += 8;
    Label(ui, l, Tr("kbd.bar"));
    static const char* bars[] = {"top", "bottom", "off"};
    int bar = k.bar == "bottom" ? 1 : k.bar == "off" ? 2 : 0;
    if (RadioLine(ui, l, "kbbar", Tr("kbd.bar"), {Tr("kbd.barTop"), Tr("kbd.barBottom"), Tr("kbd.off")}, bar)) {
        k.bar = bars[bar];
        changed = true;
    }
    Label(ui, l, Tr("kbd.bottom"));
    int bottom = k.bottom == "laptop" ? 1 : 0;
    if (RadioLine(ui, l, "kbbottom", Tr("kbd.bottom"), {".?123, Fn, Ctrl", Tr("kbd.bottomLaptop")}, bottom)) {
        k.bottom = bottom ? "laptop" : "default";
        changed = true;
    }
    changed |= CheckRow(ui, l, "kbtips", Tr("kbd.tips"), k.tips, Tr("kbd.tipsHint"));
    ButtonRow rb{l.x, l.y};
    if (rb.Add(ui, "kbreset", Tr("kbd.reset"))) kbd.ResetPlace();
    l.y += 64;

    Section(ui, c, Tr("kbd.typingSection"));
    auto picker = [&](const char* id, const char* label, const std::string& value, const char* page) {
        Label(ui, c, Tr(label));
        ui.R().Text(value, c.x, c.y + 14, 24, kText, Face::SemiBold);
        const float bw = ButtonWidth(ui, Tr("kbd.change"));
        ui.NextLabel(std::string(Tr(label)) + ", " + value);
        if (ui.Button(id, {c.x + c.w - bw, c.y, bw, 54}, Tr("kbd.change"))) {
            app.ToggleWindow("keyboard", true);
            kbd.OpenPicker(page);
        }
        c.y += 66;
    };
    const kb::Lang& lang = data.Language(k.lang);
    picker("kblang", "kbd.language", lang.name, "lang");
    picker("kbfmt", "kbd.layout", k.fmt == "default" || !lang.reformat ? lang.native : data.FormatName(k.fmt), "fmt");
    if (lang.romaji) changed |= CheckRow(ui, c, "kbpcime", Tr("kbd.pcIme"), k.pcIme, Tr("kbd.pcImeHint"));
    changed |= CheckRow(ui, c, "kbwords", Tr("kbd.words"), k.words);
    changed |= CheckRow(ui, c, "kbpreview", Tr("kbd.preview"), k.preview);
    c.y += 8;
    Label(ui, c, Tr("kbd.hold"));
    int hold = k.hold == "shift" ? 1 : 0;
    if (RadioLine(ui, c, "kbhold", Tr("kbd.hold"), {Tr("kbd.holdRepeat"), Tr("kbd.holdShift")}, hold)) {
        k.hold = hold ? "shift" : "repeat";
        changed = true;
    }
    Label(ui, c, Tr("kbd.sound"));
    static const char* sounds[] = {"deep", "light", "off"};
    int sound = k.sound == "light" ? 1 : k.sound == "off" ? 2 : 0;
    if (RadioLine(ui, c, "kbsound", Tr("kbd.sound"), {Tr("kbd.soundDeep"), Tr("kbd.soundLight"), Tr("kbd.off")}, sound)) {
        k.sound = sounds[sound];
        changed = true;
    }
    if (changed) {
        kbd.ConfChanged();
        app.Settings().keyboard = k;
        app.SaveSettings();
    }
}

bool PageDesktop(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    bool changed = false;
    const float gap = 44, w = (body.w - gap) / 2;
    const float distanceBefore = s.screenDistance, curvatureBefore = s.curvature;
    // The keyboard's settings made the page longer than it is: it scrolls, with the stick (see PageGeneral).
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("desktop", body, std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, w};
    Section(ui, l, Tr("desktop.screensSection"));
    float curve = s.curvature;
    if (BarRow(ui, l, "curve", Tr("desktop.curve"), curve, 0, 1, 0.05f, s.curvature < 0.03f ? Tr("desktop.flat") : Percent(s.curvature))) {
        s.curvature = curve;
        changed = true;
    }
    l.y += 8;
    float dist = s.screenDistance;
    char hint[32];
    snprintf(hint, sizeof(hint), "%.2f m", s.screenDistance);
    if (BarRow(ui, l, "distance", Tr("desktop.distance"), dist, 0.8f, 3.f, 0.05f, hint)) {
        s.screenDistance = dist;
        changed = true;
    }
    l.y += 8;
    ButtonRow b{l.x, l.y};
    if (b.Add(ui, "arrange", Tr("btn.recenter"))) app.Recenter();
    l.y += 64;
    changed |= CheckRow(ui, l, "screen-linking", Tr("desktop.linking"), s.screenLinking, Tr("desktop.linkingHint"));
    l.y += 8;
    changed |= CheckRow(ui, l, "level-snap", Tr("desktop.levelSnap"), s.levelSnap, Tr("desktop.levelSnapHint"));
    l.y += 8;
    // The PC's picture, adjusted here: shows at once, also on a desktop that isn't changing.
    Section(ui, l, Tr("desktop.pictureSection"));
    float brightness = s.desktopBrightness;
    if (BarRow(ui, l, "brightness", Tr("desktop.brightness"), brightness, DesktopPostProcess::kMinBrightness,
               DesktopPostProcess::kMaxBrightness, 0.05f, Percent(s.desktopBrightness))) {
        s.desktopBrightness = brightness;
        changed = true;
    }
    l.y += 8;
    float contrast = s.desktopContrast;
    if (BarRow(ui, l, "contrast", Tr("desktop.contrast"), contrast, DesktopPostProcess::kMinContrast,
               DesktopPostProcess::kMaxContrast, 0.05f, Percent(s.desktopContrast))) {
        s.desktopContrast = contrast;
        changed = true;
    }
    l.y += 8;
    float sharpening = s.desktopSharpening;
    if (BarRow(ui, l, "sharpening", Tr("desktop.sharpening"), sharpening, DesktopPostProcess::kMinSharpening,
               DesktopPostProcess::kMaxSharpening, 0.05f,
               s.desktopSharpening < 0.001f ? Tr("desktop.sharpeningOff") : Percent(s.desktopSharpening))) {
        s.desktopSharpening = sharpening;
        changed = true;
    }

    Column c{body.x + w + gap, body.y - scroll, w};
    Section(ui, c, Tr("desktop.qualitySection"));
    Label(ui, c, Tr("desktop.fpsLabel"));
    int fpsI = s.desktopFps == 0 ? 0 : s.desktopFps <= 30 ? 1 : s.desktopFps <= 60 ? 2 : 3;
    const std::vector<std::string> fps = {Tr("fps.auto"), "30", "60", "90"};
    if (RadioGrid(ui, c, "dfps", Tr("vr.fpsA11y"), fps, fpsI, 2)) {
        static const int v[] = {0, 30, 60, 90};
        s.desktopFps = v[fpsI];
        changed = true;
    }
    c.y += 8;
    changed |= CheckRow(ui, c, "sharp", Tr("desktop.sharpText"), s.sharpLayers, Tr("desktop.sharpHint"));
    c.y += 8;
    changed |= CheckRow(ui, c, "desktop-input", Tr("desktop.input"), s.desktopInput, Tr("desktop.inputHint"));
    c.y += 8;
    changed |= CheckRow(ui, c, "laser-sleep", Tr("desktop.laserSleep"), s.desktopLaserAutoSleep,
                        Tr("desktop.laserSleepHint"));
    l.y = c.y = std::max(l.y, c.y);
    KeyboardSettings(ui, l, c);
    contentBottom = std::max(l.y, c.y) + scroll;
    ui.EndScroll();
    if (changed) app.UpdateScreenShape(distanceBefore, curvatureBefore);
    return changed;
}

bool PageEnvironment(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    UiRenderer& R = ui.R();
    bool changed = false;
    const auto& envs = Environments();
    const float gap = 16, cardW = (body.w - 2 * gap) / 3, cardH = 186;
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("environment", body, std::max(0.f, contentBottom - body.y), false);
    int shown = 0;
    float y = body.y - scroll;
    for (const EnvironmentInfo& e : envs) {
        if (e.id == Environment::Passthrough && !app.Xr().PassthroughSupported()) continue;
        const Rect card{body.x + (shown % 3) * (cardW + gap), body.y - scroll + (shown / 3) * (cardH + gap), cardW, cardH};
        y = card.Bottom();
        shown++;
        const std::string id = std::string("env-") + e.key;
        const bool sel = s.environment == e.key;
        ui.NextLabel(Tr((std::string("env.") + e.key).c_str()));
        if (ui.Hit(id.c_str(), card)) {
            s.environment = e.key;
            changed = true;
        }
        const Rect pic{card.x, card.y, card.w, 146};
        const Texture& thumb = app.EnvironmentThumbnail(e.key);
        if (thumb.id) {
            R.Image(thumb.id, pic, kRadius);
            R.RectBorder(pic, Color(0, 0, 0, 0), kRadius, kLine, 2.f);
        } else {
            // Your own room: no picture to show. The tile stays plain.
            R.RectFill(pic, kControl, kRadius);
        }
        if (sel) {
            R.RectBorder(pic, Color(0, 0, 0, 0), kRadius, kAccent, 4.f);
            R.RectFill({pic.Right() - 44, pic.y + 12, 32, 32}, kAccent, 3);
            R.Icon("check", pic.Right() - 28, pic.y + 28, 28, kOnAccent);
        }
        ui.HoverLighten(pic, ui.IsHot(id.c_str()) ? 1.f : 0.f);
        R.TextIn(e.name, {card.x, pic.Bottom() + 2, card.w, 38}, 20, kText, sel ? Face::SemiBold : Face::Medium);
    }
    Column c{body.x, y + 14, cardW * 2 + gap};
    if (app.Xr().PassthroughMaskSupported()) {
        const std::string& passthroughError = app.Xr().PassthroughMaskError();
        changed |= CheckRow(ui, c, "passthrough-hands", Tr("env.passthroughHands"), s.passthroughHands,
                            s.passthroughHands && !passthroughError.empty() ? passthroughError : Tr("env.passthroughHandsHint"));
        if (s.passthroughHands && app.Device().ArmsSupported(app.Xr())) {
            if (CheckRow(ui, c, "passthrough-arms", Tr("env.passthroughArms"), s.passthroughArms,
                         Tr("env.passthroughArmsHint"))) {
                changed = true;
                if (s.passthroughArms && app.Device().BodyExcludesFingers()) s.fingersWithControllers = false;
            }
        }
    }
    changed |= CheckRow(ui, c, "vr-background", Tr("env.vrBackground"), s.desktopVrBackground,
                        Tr("env.vrBackgroundHint"));
    if (s.desktopVrBackground) {
        float mbps = float(s.desktopVrBitrateMbps);
        if (BarRow(ui, c, "vr-bg-bitrate", Tr("env.vrBackgroundBitrate"), mbps,
                   float(rc::kVrBackdropMinBitrateMbps), float(rc::kVrBackdropMaxBitrateMbps), 2.f,
                   std::to_string(s.desktopVrBitrateMbps) + " Mbps", true,
                   float(rc::kVrBackdropDefaultBitrateMbps))) {
            s.desktopVrBitrateMbps = rc::ClampVrBackdropBitrateMbps(int(std::lround(mbps)));
            changed = true;
        }
        float blur = s.desktopVrBlur;
        const std::string blurLabel = s.desktopVrBlur < 0.01f ? Tr("kbd.off") : Percent(s.desktopVrBlur);
        if (BarRow(ui, c, "vr-bg-blur", Tr("env.vrBackgroundBlur"), blur,
                   rc::kVrBackdropMinBlurScale, rc::kVrBackdropMaxBlurScale, 0.1f, blurLabel, true,
                   rc::kVrBackdropDefaultBlurScale)) {
            s.desktopVrBlur = rc::ClampVrBackdropBlurScale(std::round(blur * 10.f) / 10.f);
            changed = true;
        }
    }
    float b = s.skyBrightness;
    if (BarRow(ui, c, "brightness", Tr("env.brightness"), b, 0.3f, 1.6f, 0.05f, Percent(s.skyBrightness), true, 1.f)) {
        s.skyBrightness = b;
        changed = true;
    }
    contentBottom = c.y + scroll;
    ui.EndScroll();
    return changed;
}

bool PageGeneral(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    bool changed = false;
    const float gap = 44, w = (body.w - gap) / 2;
    // The page fit exactly until the language row arrived; a longer language scrolls now.
    // The content height comes from the frame before: layout only moves when the language
    // does. No drag to scroll: the trigger pull alone moves the ray past the drag
    // threshold, which would cancel every press on the page. Stick scrolling is enough.
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("general", body, std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, w};
    Section(ui, l, Tr("general.audioSection"));
    changed |= CheckRow(ui, l, "audio", Tr("general.playSound"), s.streamAudio);
    l.y += 8;
    float v = s.volume;
    if (BarRow(ui, l, "volume", Tr("general.volume"), v, 0, 1, 0.05f, Percent(s.volume), s.streamAudio)) {
        s.volume = v;
        changed = true;
    }
    const bool micAllowed = Platform::HasMicPermission();
    // Without the permission the box shows off and can't be changed.
    bool mic = s.micPassthrough && micAllowed;
    // The connected PC reports which virtual microphone it routes to.
    std::string micName = "RinCast Microphone";
    const json& info = app.ServerInfo();
    if (info.contains("audioDriver") && info["audioDriver"].value("devices", "") == "steam")
        micName = "Steam Streaming Microphone";
    if (CheckRow(ui, l, "mic", Tr("general.useMic"), mic,
                 micAllowed ? Trf("general.micOnPc", {{"mic", micName}})
                            : Trf("general.micPermission", {{"where", std::string(app.Device().SettingsName())}}),
                 micAllowed)) {
        s.micPassthrough = mic;
        changed = true;
    }
    l.y += 8;
    float mv = s.micVolume;
    if (BarRow(ui, l, "micvolume", Tr("general.micVolume"), mv, 0, 2, 0.05f, Percent(s.micVolume), mic, 1.f)) {
        s.micVolume = mv;
        changed = true;
    }
    changed |= CheckRow(ui, l, "mic-ns", Tr("general.micNoiseSuppression"), s.micNoiseSuppression,
                        Tr("general.micNoiseSuppressionHint"), mic);
    Section(ui, l, Tr("general.controllersSection"));
    changed |= CheckRow(ui, l, "haptics", Tr("general.haptics"), s.haptics);
    l.y += 8;
    float sp = s.scrollSpeed;
    char spHint[16];
    snprintf(spHint, sizeof(spHint), "%.1f×", s.scrollSpeed);
    if (BarRow(ui, l, "scroll", Tr("general.scrollSpeed"), sp, 0.3f, 3, 0.1f, spHint, true, 1.f)) {
        s.scrollSpeed = sp;
        changed = true;
    }
    changed |= CheckRow(ui, l, "menu-switch", Tr("general.menuSwitch"), s.menuSwitchesMode, Tr("general.menuSwitchHint"));
    changed |= CheckRow(ui, l, "freeze-hands", Tr("general.freezeHands"), s.freezeHandsOnDesktop, Tr("general.freezeHandsHint"));
    changed |= CheckRow(ui, l, "stats-sticks", Tr("general.statsSticks"), s.statsSticks, Tr("general.statsSticksHint"));
    changed |= CheckRow(ui, l, "stick-touch", Tr("general.ignoreUntouchedStick"), s.ignoreUntouchedStick,
                        Tr("general.ignoreUntouchedStickHint"));
    Section(ui, l, Tr("general.screenshots"));
    changed |= CheckRow(ui, l, "autosend", Tr("general.autoSaveToPc"), s.autoSendScreenshots, Tr("general.autoSaveToPcHint"));
    // SteamVR's play space; on the VR quality page there's no room. (PICO always uses the
    // stage, where its trackers are.)
    if (!app.Device().PreferStageSpace()) {
        Section(ui, l, Tr("vr.tracking"));
        changed |= CheckRow(ui, l, "fixed-space", Tr("vr.fixedSpace"), s.fixedPlaySpace, Tr("vr.fixedSpaceHint"));
    }

    Column c{body.x + w + gap, body.y - scroll, w};
    Section(ui, c, Tr("general.connectingSection"));
    changed |= CheckRow(ui, c, "autoconnect", Tr("general.autoConnect"), s.autoConnect, Tr("general.autoConnectHint"));
    changed |= CheckRow(ui, c, "autosteamvr", Tr("general.autoSteamVr"), s.autoLaunchSteamVr, Tr("general.autoSteamVrHint"));
    {
        // The headset asks once whether RinCast may use the cable.
        using U = Platform::UsbNetwork;
        const U& u = app.UsbNetwork();
        const std::string hint = !s.usbCable ? Tr("general.usbHint.wifi")
                                 : u.state == U::Connected ? (u.kbps >= 1000000 ? Tr("general.usbHint.usb3") : Tr("general.usbHint.usb2"))
                                 : u.state == U::NotAllowed ? Tr("general.usbHint.notAllowed")
                                                            : Tr("general.usbHint.waiting");
        bool usb = s.usbCable;
        if (CheckRow(ui, c, "usbcable", Tr("general.usbCable"), usb, hint)) app.SetUsbCable(usb);
    }
    Section(ui, c, Tr("general.interfaceSection"));
    Label(ui, c, Tr("general.sizeLabel"));
    // Larger would no longer fit in view.
    static const std::vector<std::string> sizes = {"100%", "115%", "130%"};
    int sizeI = s.uiScale > 1.2f ? 2 : s.uiScale > 1.05f ? 1 : 0;
    if (RadioLine(ui, c, "uisize", Tr("general.sizeLabel"), sizes, sizeI)) {
        static const float sv[] = {1.f, 1.15f, 1.3f};
        s.uiScale = sv[sizeI];
        app.ApplyAccessibility();
        changed = true;
    }
    c.y += 4;
    if (CheckRow(ui, c, "contrast", Tr("general.highContrast"), s.highContrast)) {
        app.ApplyAccessibility();
        changed = true;
    }
    changed |= CheckRow(ui, c, "sounds", Tr("general.uiSounds"), s.uiSounds);
    changed |= CheckRow(ui, c, "music", Tr("general.music"), s.music, Tr("general.musicHint"));
    changed |= CheckRow(ui, c, "readaloud", Tr("general.readAloud"), s.readAloud, Tr("general.readAloudHint"));
    if (CheckRow(ui, c, "stats", Tr("general.perfOverlay"), s.showStats)) {
        app.ToggleWindow("stats", s.showStats && app.CurrentMode() != Mode::Home);
        changed = true;
    }
    c.y += 4;
    // The language, named in its own words so it's findable in any UI. What's selected is
    // the stored choice: with "auto", the radio stays on "auto" even though the resolved
    // language is a concrete one.
    Label(ui, c, Tr("general.language"));
    size_t langCount = 0;
    const auto* langs = LanguageChoices(langCount);
    std::vector<std::string> langNames;
    int langI = 0;
    for (size_t i = 0; i < langCount; i++) {
        langNames.push_back(langs[i].name);
        if (s.language == langs[i].code) langI = int(i) + 1;
    }
    // Index 0 is "auto", which follows the headset's system language.
    langNames.insert(langNames.begin(), Tr("language.auto"));
    if (RadioLine(ui, c, "language", Tr("general.language"), langNames, langI)) {
        s.language = langI == 0 ? "auto" : langs[size_t(langI) - 1].code;
        SetLanguage(s.language, Platform::SystemLocale());
        app.SaveSettings();
        changed = true;
    }
    // Hand the measured content height to the next frame, for the scroll range.
    // The columns start scrolled, so their end positions come back up by the offset.
    contentBottom = std::max(l.y, c.y) + scroll;
    ui.EndScroll();
    return changed;
}

void PageAccount(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    UiRenderer& R = ui.R();
    const auto st = app.Account().State();
    switch (st) {
        case Cloud::SignInState::SignedOut:
        case Cloud::SignInState::Error: {
            float y = Message(ui, body, Tr("account.reachTitle"), Tr("account.reachHint"));
            if (st == Cloud::SignInState::Error) y += R.WrapText(app.Account().Error(), {body.x, y, std::min(body.w, 680.f), 90}, 21, kDanger, Face::Medium, 30) + 14;
            ButtonRow b{body.x, y};
            if (b.Add(ui, "getcode", Tr("btn.signIn"), ButtonStyle::Primary)) app.Account().BeginSignIn();
            break;
        }
        case Cloud::SignInState::RequestingCode:
            Message(ui, body, Tr("account.gettingCode"), {}, kText, true);
            break;
        case Cloud::SignInState::WaitingForApproval: {
            const std::string code = app.Account().UserCode();
            static std::string announced;
            if (code != announced) {
                announced = code;
                std::string spaced;
                for (char c : code) if (c != '-') { spaced += c; spaced += ' '; }
                ui.Announce(Trf("account.codeAnnounce", {{"code", spaced}}));
            }
            R.Text(Tr("account.enterCode"), body.x, body.y, 28, kText, Face::SemiBold);
            R.Text(code, body.x, body.y + 54, 70, kText, Face::SemiBold);
            std::string url = app.Account().VerificationUrl();
            const size_t scheme = url.find("://");
            if (scheme != std::string::npos) url = url.substr(scheme + 3);
            const float top = body.y + 158;
            const float h = R.WrapText(Trf("account.goTo", {{"url", url}}),
                                       {body.x, top, std::min(body.w, 680.f), 90}, 21, kMuted, Face::Medium, 30);
            const float y = top + h + 20;
            R.Text(Tr("account.waitingConfirm"), body.x, y, 21, kText);
            ui.Spinner(body.x + R.Measure(Tr("account.waitingConfirm"), 21, Face::Medium) + 24, y + 13, 12, kText);
            ButtonRow b{body.x, y + 46};
            if (b.Add(ui, "cancel-signin", Tr("btn.cancel"))) app.Account().CancelSignIn();
            break;
        }
        case Cloud::SignInState::SignedIn: {
            const float y = Message(ui, body, Trf("account.signedInAs", {{"name", app.Account().UserName()}}));
            static float signOutArmed = -100;
            const bool armed = ui.Time() - signOutArmed < 4.f;
            ButtonRow b{body.x, y};
            if (b.Add(ui, "signout", armed ? Tr("btn.signOutAgain") : Tr("btn.signOut"), armed ? ButtonStyle::Danger : ButtonStyle::Secondary)) {
                if (armed) app.Account().SignOut();
                else signOutArmed = ui.Time();
            }
            break;
        }
    }
    if (s.cloudServer != HeadsetSettings{}.cloudServer) R.TextIn(Trf("account.serverLine", {{"server", s.cloudServer}}), {body.x, body.Bottom() - 30, body.w, 30}, 18, kMuted);
}

void PageHelp(Ui& ui, const Rect& body) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("help", body, std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, body.w};
    Section(ui, l, Tr("help.section"));
    struct Line {
        const char* input;
        const char* action;
    };
    // With menuSwitchesMode the left menu twice switches sides, and the menu is A and B held.
    const bool switching = app.Settings().menuSwitchesMode;
    const Line helpLines[] = {{"help.input1", "help.action1"},
                              {"help.input2", "help.action2"},
                              {"help.input3", "help.action3"},
                              {"help.input4", "help.action4"},
                              {"help.inputBack", "help.actionBack"},
                              {"help.input5", "help.action5"},
                              {"help.input6", "help.action6"},
                              {"help.input7", "help.action7"},
                              {"help.inputKeyboard", "help.actionKeyboard"},
                              {switching ? "help.input8Switch" : "help.input8", "help.action8"},
                              {switching ? "help.input9" : nullptr, "help.action9"}};
    for (const Line& line : helpLines) {
        if (!line.input) continue;
        ui.Divider(l.x, l.y, l.w);
        R.Text(Tr(line.action), l.x, l.y + 10, 21, kText);
        const float h = R.WrapText(Tr(line.input), {l.x + 270, l.y + 10, l.w - 270, 60}, 21, kMuted, Face::Medium, 28);
        l.y += h + 19;
    }
    ui.Divider(l.x, l.y, l.w);
    l.y += 6;
    Section(ui, l, std::string("RinCast ") + kVersion);
    const json& info = app.ServerInfo();
    if (!info.empty()) {
        R.Text(info.value("pcName", "") + ": Streamer " + info.value("version", "") + ", " + info.value("os", "") + ", " + info.value("gpu", ""), l.x, l.y, 20, kMuted);
        l.y += 34;
    }
    l.y += R.WrapText(Tr("help.license"),
                      {l.x, l.y, l.w, 90}, 20, kMuted, Face::Medium, 28) + 12;
    // CC-BY: title, author, license and where to find them, for each track.
    for (const MusicTrack& t : kMusicTracks) {
        R.Text(std::string("'") + t.title + "' by Scott Buckley - released under CC-BY 4.0. www.scottbuckley.com.au", l.x, l.y, 18, kMuted);
        l.y += 26;
    }
    contentBottom = l.y + scroll;
    ui.EndScroll();
}

void BuildMain(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    const bool connected = Connected(app);
    const float navW = 248, statusH = connected ? 82 : 2;
    const float statusY = r.Bottom() - statusH;
    R.RectFill({r.x + navW, r.y + 2, 2, statusY - r.y - 2}, kLine);

    Logo(ui, r.x + 44, r.y + 44, 44);
    R.Text("RinCast", r.x + 76, r.y + 28, 27, kText, Face::SemiBold);

    static const char* names[kPageCount] = {"nav.pcs", "nav.games", "nav.vrQuality", "nav.desktop", "nav.environment", "nav.general", "nav.account", "nav.help"};
    float ny = r.y + 84;
    for (int i = 0; i < kPageCount; i++) {
        const Rect row{r.x + 12, ny, navW - 24, 52};
        const std::string id = std::string("nav-") + names[i];
        ui.NextLabel(Tr(names[i]));
        if (ui.Row(id.c_str(), row, g_page == i)) ShowPage(app, i);
        const Color fg = g_page == i || ui.IsHot(id.c_str()) ? kText : kMuted;
        R.TextIn(Tr(names[i]), {row.x + 16, row.y, row.w - 24, row.h}, 22, fg, g_page == i ? Face::SemiBold : Face::Medium);
        ny += 54;
    }
    if (connected) {
        R.RectFill({r.x + 12, statusY - 14 - 54 - 12, navW - 24, 2}, kLine);
        if (ui.Button("nav-close", {r.x + 12, statusY - 14 - 54, navW - 24, 54}, Tr("btn.hideMenu"), nullptr, ButtonStyle::Quiet)) app.ToggleWindow("home", false);
        // Live numbers along the bottom, on every page.
        R.RectFill({r.x + 2, statusY, r.w - 4, 2}, kLine);
        const auto st = app.CurrentStats();
        const float sx = r.Right() - 36;
        if (g_page != kComputers) Stat(ui, r.x + 28, statusY + 14, Tr("stat.connectedTo"), app.Client().ServerName());
        Stat(ui, sx, statusY + 14, Tr("stat.bitrate"), st.mbps > 0 ? FormatMs(st.mbps) + " Mbps" : "–", Align::Right);
        Stat(ui, sx - 180, statusY + 14, Tr("stat.fps"), st.fps > 0 ? FormatMs(st.fps) + " fps" : "–", Align::Right, app.CurrentMode() == Mode::Vr && PoorFrameRate(st, app.Settings().refreshRate));
        Stat(ui, sx - 360, statusY + 14, Tr("stat.latency"), st.latencyMs > 0 ? FormatMs(st.latencyMs) + " ms" : "–", Align::Right, PoorLatency(st));
    }

    // A lost connection, a retry or a failure is news on any page.
    static bool wasTrouble = false;
    const bool trouble = app.Reconnecting() || !app.ConnectionProblem().empty();
    if (trouble && !wasTrouble) g_page = kComputers;
    wasTrouble = trouble;

    const Rect body{r.x + navW + 36, r.y + 30, r.w - navW - 72, statusY - r.y - 54};
    bool changed = false;
    switch (g_page) {
        case kComputers: PageComputers(ui, body); break;
        case kGames: PageGames(ui, body); break;
        case kVrGames: changed = PageVrQuality(ui, body); break;
        case kDesktop: changed = PageDesktop(ui, body); break;
        case kEnvironment: changed = PageEnvironment(ui, body); break;
        case kGeneral: changed = PageGeneral(ui, body); break;
        case kAccount: PageAccount(ui, body); break;
        case kHelp: PageHelp(ui, body); break;
    }
    if (changed) app.ApplyStreamSettings();
}

// ---- Dock ---------------------------------------------------------------------

// The dock's canvas: the connection summary, then the buttons in groups.
constexpr int kDockCanvasW = 1300, kDockCanvasH = 112;

void BuildDock(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    // Connection summary.
    const auto st = app.CurrentStats();
    const bool slow = st.latencyMs >= 80;  // the same line the PC draws
    R.TextIn(app.Client().ServerName(), {r.x + 24, r.y + 18, 176, 36}, 21, kText, Face::SemiBold);
    const std::string sub = st.latencyMs > 0 ? Trf("dock.latency", {{"ms", FormatMs(st.latencyMs)}}) + (slow ? Tr("net.slowSuffix") : "") : app.Client().IsVpn() ? Tr("pcDetail.vpn") : app.Client().IsRemote() ? Tr("net.overInternet") : Tr("net.connected");
    R.TextIn(sub, {r.x + 24, r.y + 54, 176, 30}, 19, slow ? kWarn : kMuted);
    R.RectFill({r.x + 212, r.y + 14, 2, r.h - 28}, kLine);

    const HeadsetSettings& s = app.Settings();
    const bool micOn = s.micPassthrough && Platform::HasMicPermission();
    const bool muted = micOn && app.MicMuted();
    struct Btn {
        const char* id;
        const char* icon;
        const char* label;
    };
    // The labels are i18n keys; "SteamVR" isn't one and Tr passes it through.
    const Btn btns[] = {{"monitors", "desktop_windows", "nav.desktop"}, {"screens", "monitor", "dock.screens"},
                        {"games", "sports_esports", "nav.games"}, {"keyboard", "keyboard", "dock.keyboard"},
                        {"menu", "apps", "dock.menu"},
                        {"mic", micOn && !muted ? "mic" : "mic_off", muted ? "dock.muted" : micOn ? "dock.mic" : "dock.micOff"},
                        {"audio", "volume_up", "dock.audio"}, {"shortcuts", "keyboard_tab", "dock.shortcuts"},
                        {"steamvr", "rocket_launch", app.VrRunning() ? "btn.backToVr" : "dock.steamvr"}, {"recenter", "center_focus_strong", "btn.recenter"},
                        {"disconnect", "logout", "btn.disconnect"}};
    const float bw = 90, gap = 4;
    float x = r.x + 224;
    int index = 0;
    for (const auto& b : btns) {
        // Toggles and panels, the microphone and the PC, one-shot actions, then the way out.
        if (index == 5 || index == 8 || index == 10) {
            R.RectFill({x + 4, r.y + 14, 2, r.h - 28}, kLine);
            x += 14;
        }
        index++;
        const Rect br{x, r.y + 8, bw, r.h - 16};
        const std::string id = b.id;
        const bool panel = app.IsVisible("home");
        const DockPopup popup = app.CurrentDockPopup();
        bool active = false;
        if (id == "monitors") active = app.MonitorsVisible();
        if (id == "screens") active = popup == DockPopup::Monitors;
        if (id == "games") active = panel && g_page == kGames;
        if (id == "keyboard") active = app.IsVisible("keyboard");
        if (id == "menu") active = panel;
        if (id == "audio") active = popup == DockPopup::Audio;
        if (id == "shortcuts") active = popup == DockPopup::Shortcuts;
        // Disconnecting takes a second press within a few seconds: it ends what you're doing.
        const bool armed = id == "disconnect" && ui.Time() - g_disconnectArmed < 4.f;
        if (armed) R.RectFill(br, kDangerFill, kRadius);
        // Muted stands out: whatever is said isn't heard on the PC.
        if (id == "mic" && muted) R.RectFill(br, kDangerFill, kRadius);
        if (ui.IconButton(b.id, br, armed ? "warning" : b.icon, active, armed ? Tr("btn.pressAgain") : Tr(b.label))) {
            const float anchor = br.x + br.w / 2 - r.x;
            if (id == "monitors") app.ShowMonitors(!app.MonitorsVisible());
            if (id == "screens") app.ToggleDockPopup(DockPopup::Monitors, anchor);
            if (id == "audio") app.ToggleDockPopup(DockPopup::Audio, anchor);
            if (id == "shortcuts") app.ToggleDockPopup(DockPopup::Shortcuts, anchor);
            if (id == "mic") {
                if (micOn) {
                    app.SetMicMuted(!muted);
                    ui.Announce(Tr(muted ? "dock.mic" : "dock.muted"));
                } else if (Platform::HasMicPermission()) {
                    // Off in the settings: one press turns it on, unmuted.
                    app.SetMicMuted(false);
                    app.Settings().micPassthrough = true;
                    app.ApplyStreamSettings();
                } else {
                    app.ToggleDockPopup(DockPopup::Audio, anchor);  // says why it can't
                }
            }
            if (id == "games") {
                if (panel && g_page == kGames) {
                    app.ToggleWindow("home", false);
                } else {
                    ShowPage(app, kGames);
                    app.ToggleWindow("home", true);
                }
            }
            if (id == "steamvr") app.LaunchSteamVr();
            if (id == "keyboard") app.ToggleWindow("keyboard");
            if (id == "recenter") app.Recenter();
            // Back to wherever you were.
            if (id == "menu") {
                if (!panel && g_page == kGames) app.RequestGames();
                app.ToggleWindow("home", !panel);
            }
            if (id == "disconnect") {
                if (armed) app.Disconnect();
                else g_disconnectArmed = ui.Time();
            }
        }
        x += bw + gap;
    }
}

// ---- Dock popups -----------------------------------------------------------------

void PopupTitle(Ui& ui, const Rect& r, const char* icon, const std::string& title) {
    ui.R().Icon(icon, r.x + 40, r.y + 38, 30, kAccent);
    ui.R().TextIn(title, {r.x + 66, r.y + 18, r.w - 90, 40}, 24, kText, Face::SemiBold);
}

void BuildAudioPopup(Ui& ui, const Rect& r) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    PopupTitle(ui, r, "volume_up", Tr("dock.audio"));
    Column c{r.x + 28, r.y + 70, r.w - 56};
    bool changed = CheckRow(ui, c, "audio", Tr("general.playSound"), s.streamAudio);
    float v = s.volume;
    if (BarRow(ui, c, "volume", Tr("general.volume"), v, 0, 1, 0.05f, Percent(s.volume), s.streamAudio)) {
        s.volume = v;
        changed = true;
    }
    const bool micAllowed = Platform::HasMicPermission();
    bool mic = s.micPassthrough && micAllowed;
    if (CheckRow(ui, c, "mic", Tr("general.useMic"), mic,
                 micAllowed ? std::string() : Trf("general.micPermission", {{"where", std::string(app.Device().SettingsName())}}),
                 micAllowed)) {
        s.micPassthrough = mic;
        if (mic) app.SetMicMuted(false);
        changed = true;
    }
    float mv = s.micVolume;
    if (BarRow(ui, c, "micvolume", Tr("general.micVolume"), mv, 0, 2, 0.05f, Percent(s.micVolume), mic, 1.f)) {
        s.micVolume = mv;
        changed = true;
    }
    changed |= CheckRow(ui, c, "mic-ns", Tr("general.micNoiseSuppression"), s.micNoiseSuppression, {}, mic);
    if (app.HasCompanions()) {
        c.y -= 4;
        ui.Divider(c.x, c.y, c.w);
        c.y += 10;
        if (CheckRow(ui, c, "comp-audio", Tr("audio.companionSound"), s.companionAudio)) changed = true;
        float cv = s.companionVolume;
        if (BarRow(ui, c, "comp-vol", Tr("audio.companionVolume"), cv, 0, 1, 0.05f, Percent(s.companionVolume),
                   s.companionAudio)) {
            s.companionVolume = cv;
            changed = true;
        }
        const auto hosts = app.ConnectedHosts();
        const float gap = 8.f;
        const float bw = (c.w - gap * float(std::max<size_t>(1, hosts.size()) - 1)) / float(std::max<size_t>(1, hosts.size()));
        float bx = c.x;
        for (const auto& h : hosts) {
            const bool muted = app.HostAudioMuted(h.hostIndex);
            const std::string bid = "host-mute#" + std::to_string(h.hostIndex);
            const std::string label = muted ? (h.name + " (" + Tr("audio.hostMuted") + ")") : h.name;
            if (ui.Button(bid.c_str(), {bx, c.y + 4, bw, 42}, label, muted ? nullptr : "volume_up",
                          muted ? ButtonStyle::Secondary : ButtonStyle::Primary)) {
                app.SetHostAudioMuted(h.hostIndex, !muted);
            }
            bx += bw + gap;
        }
    }
    if (changed) app.ApplyStreamSettings();
}

void BuildShortcutsPopup(Ui& ui, const Rect& r) {
    App& app = *g_app;
    PopupTitle(ui, {r.x, r.y, r.w - (app.HasCompanions() ? 250.f : 0.f), r.h}, "keyboard_tab", Tr("shortcuts.title"));
    if (app.HasCompanions()) {
        const std::string targetLabel = Trf("shortcuts.target", {{"name", app.FocusedHostName()}});
        if (ui.Button("sc-target", {r.Right() - 266, r.y + 16, 246, 42}, targetLabel,
                      HostIcon(app.FocusedHostOs()), ButtonStyle::Secondary)) {
            app.CycleFocusedHost();
        }
    }
    size_t count = 0;
    const DesktopShortcut* shortcuts = ShortcutsForOs(app.FocusedHostOs(), count);
    const int cols = 4;
    const float pad = 20, cellGap = 8;
    const float cw = (r.w - 2 * pad - (cols - 1) * cellGap) / cols, chh = 100;
    for (int i = 0; i < int(count); i++) {
        const DesktopShortcut& sc = shortcuts[i];
        const Rect cell{r.x + pad + (i % cols) * (cw + cellGap), r.y + 74 + (i / cols) * (chh + cellGap), cw, chh};
        ui.NextLabel(std::string(Tr(sc.labelKey)) + ", " + sc.keysText);
        const bool clicked = ui.Row(sc.id, cell);
        ui.R().RectBorder(cell, Color(0, 0, 0, 0), kRadius, kLine, 1.5f);
        ui.R().TextIn(Tr(sc.labelKey), {cell.x + 6, cell.y + 16, cell.w - 12, 36}, 20, kText, Face::SemiBold, Align::Center);
        ui.R().TextIn(sc.keysText, {cell.x + 6, cell.y + 56, cell.w - 12, 28}, 17, kMuted, Face::Medium, Align::Center);
        if (clicked && app.Settings().desktopInput)
            app.SendKeyChord(sc.chord, sc.chord[2] ? 3 : sc.chord[1] ? 2 : 1);
    }
}

void BuildMonitorsPopup(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    PopupTitle(ui, r, "monitor", Tr("dock.screens"));
    const auto hosts = app.ConnectedHosts();
    const bool showHeaders = app.HasCompanions();
    static float lastH = 260.f;
    const Rect area{r.x + 12, r.y + 68, r.w - 24, r.h - 68 - 84};
    const float scroll = ui.BeginScroll("mon-popup", area, lastH);
    const float startY = area.y - scroll;
    float y = startY;
    for (const auto& h : hosts) {
        if (showHeaders) {
            R.Icon(HostIcon(h.os), area.x + 22, y + 18, 24, kAccent);
            const std::string status = h.state == StreamClient::State::Connected ? ""
                                     : !h.problem.empty() ? (" — " + h.problem)
                                     : !h.statusText.empty() ? (" — " + h.statusText) : "";
            const float maxNameW = h.hostIndex != kPrimaryHost ? area.w - 170 : area.w - 50;
            R.TextIn(h.name + status, {area.x + 42, y + 4, maxNameW, 28}, 19, kText, Face::SemiBold);
            if (h.hostIndex != kPrimaryHost) {
                const std::string bid = "host-disc#" + std::to_string(h.hostIndex);
                if (ui.Button(bid.c_str(), {area.Right() - 124, y + 1, 116, 32}, Tr("computers.disconnectSub")))
                    app.DisconnectCompanion(h.hostIndex, true);
            }
            y += 38;
        }
        if (h.monitors.empty()) {
            R.TextIn(Tr("monitors.none"), {area.x + 16, y, area.w - 32, 44}, 19, kMuted);
            y += 48;
            continue;
        }
        for (const MonitorInfo& m : h.monitors) {
            const Rect row{area.x + 4, y, area.w - 8, 64};
            const std::string id = "mon#" + h.hostKey + "#" + m.id;
            bool shown = app.MonitorShown(h.hostKey, m.id);
            const bool streaming = shown && app.MonitorStreaming(h.hostKey, m.id);
            const float recenterW = streaming ? 54.f : 0.f;
            const Rect checkArea{row.x, row.y, row.w - recenterW, row.h};
            const std::string name = !m.name.empty() ? m.name : Trf("monitors.name", {{"n", std::to_string(m.index + 1)}});
            ui.NextLabel(name);
            // The row toggles; the box at its left says how it is, and the right button brings it in front.
            if (ui.Check(id.c_str(), checkArea, std::string(), shown)) {
                app.SetMonitorShown(h.hostKey, m.id, shown);
                if (shown && !app.MonitorsVisible()) app.ShowMonitors(true);
            }
            if (streaming) {
                const Rect rb{row.Right() - 48, row.y + 10, 44, 44};
                const std::string rbid = "mon-recenter#" + h.hostKey + "#" + m.id;
                ui.NextLabel(Tr("btn.recenter"));
                if (ui.IconButton(rbid.c_str(), rb, "center_focus_strong", false)) {
                    app.RecenterMonitor(h.hostKey, m.id);
                }
            }
            R.Icon(HostIcon(h.os), row.x + 80, row.y + 32, 30, shown ? kText : kFaint);
            const float tx = row.x + 108;
            float nameW = std::min(R.Measure(name, 21, Face::SemiBold), checkArea.Right() - tx - 108);
            R.TextIn(name, {tx, row.y + 6, nameW, 30}, 21, shown ? kText : kMuted, Face::SemiBold);
            if (m.primary) {
                const std::string badge = Tr("monitors.primary");
                const float bw = R.Measure(badge, 16, Face::SemiBold) + 18;
                const Rect b{tx + nameW + 10, row.y + 10, bw, 24};
                R.RectFill(b, kAccent.WithAlpha(0.22f), 12);
                R.TextIn(badge, b, 16, kAccent, Face::SemiBold, Align::Center);
            }
            const std::string detail = shown ? PixelSize(m.width, m.height) : PixelSize(m.width, m.height) + " · " + Tr("monitors.hidden");
            R.TextIn(detail, {tx, row.y + 36, checkArea.Right() - tx - 8, 24}, 17, kMuted);
            y += 68;
        }
    }
    if (hosts.size() <= size_t(kMaxCompanions)) {
        std::vector<DiscoveredPc> lanCandidates;
        for (const auto& pc : app.Lan().List()) {
            if (!app.IsHostConnectedOrConnecting(pc.serverId) && !pc.busy) lanCandidates.push_back(pc);
        }
        if (!lanCandidates.empty()) {
            ui.Divider(area.x + 12, y + 4, area.w - 24);
            R.Text(Tr("monitors.addHost"), area.x + 16, y + 14, 18, kMuted, Face::SemiBold);
            y += 42;
            for (const auto& pc : lanCandidates) {
                const Rect row{area.x + 4, y, area.w - 8, 56};
                R.Icon(HostIcon(DetectHostOs(pc.os)), row.x + 24, row.y + 28, 28, kText);
                const float bw = 156;
                R.TextIn(pc.name, {row.x + 52, row.y + 12, row.w - 64 - bw, 32}, 20, kText, Face::SemiBold);
                const std::string bid = "mon-add#" + pc.serverId;
                if (ui.Button(bid.c_str(), {row.Right() - bw - 8, row.y + 7, bw, 42}, Tr("computers.addScreen"),
                              "add", ButtonStyle::Primary)) {
                    app.ConnectCompanionLan(pc);
                }
                y += 62;
            }
        }
    }
    ui.EndScroll();
    lastH = std::max(0.f, y - startY);
    ButtonRow b{r.x + 28, r.Bottom() - 74};
    if (b.Add(ui, "showall", Tr("monitors.showAll"))) app.ShowAllMonitors();
    if (b.Add(ui, "resetlayout", Tr("monitors.resetLayout"))) app.ResetMonitorLayout();
}

void BuildDockPopup(Ui& ui, const Rect& r) {
    App& app = *g_app;
    if (app.CurrentDockPopup() == DockPopup::None) return;
    Background(ui, r);
    switch (app.CurrentDockPopup()) {
        case DockPopup::Audio: BuildAudioPopup(ui, r); break;
        case DockPopup::Shortcuts: BuildShortcutsPopup(ui, r); break;
        case DockPopup::Monitors: BuildMonitorsPopup(ui, r); break;
        case DockPopup::None: break;
    }
}


// ---- Stats ---------------------------------------------------------------------------

void BuildStats(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    const auto s = app.CurrentStats();
    struct Item {
        const char* label;
        std::string value;
    };
    const Item items[] = {{Tr("stat.latency"), s.latencyMs > 0 ? FormatMs(s.latencyMs) + " ms" : "–"},
                          {Tr("stat.fps"), s.fps > 0 ? FormatMs(s.fps) + " fps" : "–"},
                          {Tr("stat.bitrate"),
                           s.mbps > 0 ? (s.targetKbps > 0 ? FormatMs(s.mbps) + " / " + std::to_string(int(s.targetKbps)) + " Mbps"
                                                          : FormatMs(s.mbps) + " Mbps")
                                      : "–"},
                          {Tr("stat.decoding"), s.decodeMs > 0 ? FormatMs(s.decodeMs) + " ms" : "–"},
                          {Tr("stat.pcEncode"), s.pcEncodeMs > 0 ? FormatMs(s.pcEncodeMs) + " ms" : "–"},
                          {Tr("stat.network"), s.rttMs > 0 ? FormatMs(s.rttMs) + " ms" : "–"},
                          {Tr("stat.video"), s.codec.empty() ? "–" : s.codec + " " + PixelSize(s.width, s.height)},
                          {Tr("stat.framesLost"), std::to_string(s.pcFramesLost)}};
    for (int i = 0; i < int(std::size(items)); i++) {
        const float y = r.y + 16 + i * 38;
        R.Text(items[i].label, r.x + 22, y, 20, kMuted);
        const bool poor = (i == 0 && PoorLatency(s)) || (i == 1 && app.CurrentMode() == Mode::Vr && PoorFrameRate(s, app.Settings().refreshRate));
        R.Text(items[i].value, r.Right() - 22, y, 20, poor ? kWarn : kText, Face::SemiBold, Align::Right);
    }
    // The latency, stage by stage. Bars are shares of the whole; the biggest stands out.
    // The wait for the next screen refresh is left out: it's the display's own cadence,
    // nothing on this panel acts on it. Stages under half a millisecond stay hidden too:
    // a clock a little off pushes some of them negative, and they read as zeros.
    double total = 0, biggest = 0;
    for (int i = 0; i < kStageCount; i++) {
        if (i == kStageCompositor || s.stageMs[i] < 0.5) continue;
        total += std::max(s.stageMs[i], 0.0);
        biggest = std::max(biggest, s.stageMs[i]);
    }
    float y = r.y + 16 + std::size(items) * 38 + 6;
    ui.Divider(r.x + 22, y, r.w - 44);
    y += 16;
    if (total <= 0) {
        R.Text(Tr("stats.stagesWaiting"), r.x + 22, y, 18, kMuted);
        return;
    }
    R.Text(Tr("stats.stages"), r.x + 22, y, 20, kText, Face::SemiBold);
    y += 36;
    for (int i = 0; i < kStageCount; i++) {
        if (i == kStageCompositor || s.stageMs[i] < 0.5) continue;
        const double ms = s.stageMs[i];
        if (ms < 0) continue;
        R.Text(Tr((std::string("stage.") + kLatencyStages[i].key).c_str()), r.x + 22, y, 18, kMuted);
        R.Text(FormatMs(ms) + " ms", r.Right() - 22, y, 18, kText, Face::SemiBold, Align::Right);
        const float w = float((r.w - 44) * std::max(ms, 0.0) / total);
        R.RectFill({r.x + 22, y + 25, std::max(w, 2.f), 4}, ms == biggest ? kAccent : kEdge, 2);
        y += 40;
    }
}

// ---- Notices ---------------------------------------------------------------------------

void BuildNotices(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    if (app.Notices().empty()) return;
    const Notice& n = app.Notices().back();
    const Color c = n.level == "error" ? kDanger : n.level == "warning" ? kWarn : kText;
    const float fade = std::min(1.f, (n.life - n.age) * 2.f);
    R.RectBorder(r.Inset(1), kPanel.WithAlpha(fade), kPanelRadius, (n.level == "info" ? kPanelBorder : c).WithAlpha(fade), 2.f);
    R.Icon(n.level == "error" ? "error" : n.level == "warning" ? "warning" : "info", r.x + 42, r.y + r.h / 2, 32, c.WithAlpha(fade));
    // Something to do: the action, and a way to say no to it.
    const bool actions = !n.action.empty();
    const bool stays = actions || n.level == "error";
    const Rect text{r.x + 76, r.y, r.w - (actions ? 390 : stays ? 240 : 100), r.h};
    const float h = WrapHeight(ui, n.text, text.w, 20, 27);
    R.WrapText(n.text, {text.x, r.y + (r.h - h) / 2, text.w, h}, 20, kText.WithAlpha(fade), Face::Medium, 27);
    if (stays && !actions && ui.Button("dismiss", {r.Right() - 134, r.y + 22, 114, r.h - 44}, Tr("btn.dismiss"))) app.DismissNotice();
    if (actions) {
        const std::string label = std::string(n.action == "vr.retry" ? Tr("btn.tryAgain") : n.action.find("estart") != std::string::npos ? Tr("btn.restart") : Tr("btn.open"));
        const std::string action = n.action;
        if (ui.Button("dismiss", {r.Right() - 170 - 8 - 114, r.y + 22, 114, r.h - 44}, Tr("btn.notNow"))) app.DismissNotice();
        else if (ui.Button("action", {r.Right() - 170, r.y + 22, 150, r.h - 44}, label, nullptr, label == Tr("btn.restart") ? ButtonStyle::Danger : ButtonStyle::Primary)) {
            app.DismissNotice();
            app.RunAction(action);
        }
    }
}

// ---- VR launch ---------------------------------------------------------------------------

void BuildLaunch(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    ui.Spinner(r.x + 44, r.y + r.h / 2, 20, kText);
    R.TextIn(app.VrStateText(), {r.x + 80, r.y + 18, r.w - 320, 40}, 26, kText, Face::SemiBold);
    R.TextIn(Tr("launch.takeTime"), {r.x + 80, r.y + 58, r.w - 320, 30}, 20, kMuted);
    // SteamVR keeps starting on the PC; this only stops waiting for it here.
    if (ui.Button("launch-cancel", {r.Right() - 24 - 200, r.y + (r.h - 54) / 2, 200, 54}, Tr("btn.backToDesktop"))) app.ExitVr(true);
}

// ---- VR overlay ---------------------------------------------------------------------------

void BuildVrOverlay(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    const float pad = 24;
    R.TextIn(app.VrStateText(), {r.x + pad, r.y + 14, r.w - 400, 54}, 30, kText, Face::SemiBold);
    // The same menu opens on the desktop while SteamVR runs (double-press the menu button),
    // with the way back to VR in place of the way out of it.
    const bool inVr = app.CurrentMode() == Mode::Vr;
    const std::string close = inVr ? Tr("btn.resume") : Tr("btn.hideMenu");
    const float cw = std::max(120.f, ButtonWidth(ui, close));
    const auto s = app.CurrentStats();
    if (s.latencyMs > 0) R.TextIn(Trf("dock.latency", {{"ms", FormatMs(s.latencyMs)}}), {r.Right() - pad - cw - 246, r.y + 14, 230, 54}, 21, kMuted, Face::Medium, Align::Right);
    if (ui.Button("close", {r.Right() - pad - cw, r.y + 14, cw, 54}, close, nullptr, ButtonStyle::Primary))
        app.ToggleWindow("vr-overlay", false);
    // Left-aligned with the title, in the order you're likely to need them.
    ButtonRow b{r.x + pad, r.y + 88};
    if (inVr ? b.Add(ui, "desktop", Tr("btn.backToDesktop")) : b.Add(ui, "back-to-vr", app.VrRunning() ? Tr("btn.backToVr") : Tr("btn.startSteamvr"))) {
        if (inVr) app.ExitVr(true);
        else app.LaunchSteamVr();
    }
    if (b.Add(ui, "recenter", Tr("btn.recenter"))) app.Recenter();
    if (b.Add(ui, "stats", app.Settings().showStats ? Tr("vrOverlay.hidePerf") : Tr("vrOverlay.showPerf"))) app.ToggleStats();
    const bool armed = ui.Time() - g_disconnectArmed < 4.f;
    const Rect dis{r.Right() - pad - 180, r.y + 88, 180, 54};
    if (ui.Button("disconnect", dis, armed ? Tr("btn.pressAgain") : Tr("btn.disconnect"), nullptr, armed ? ButtonStyle::Danger : ButtonStyle::Secondary)) {
        if (armed) app.Disconnect();
        else g_disconnectArmed = ui.Time();
    }
}

}  // namespace

void SetPage(int page) { g_page = std::clamp(page, 0, kPageCount - 1); }

void ToggleMenu(App& app) {
    // Before connecting the panel always stays up, so there's nothing to show or hide.
    if (app.CurrentMode() != Mode::Home && app.CurrentMode() != Mode::Connecting) app.ToggleWindow("home");
}

void Build(App& app, WindowManager& wm) {
    g_app = &app;
    auto make = [&](const char* id, int w, int h, float widthM, bool resizable,
                    std::function<void(Ui&, const Rect&)> build) {
        Window* win = wm.Create(id, WindowKind::Ui, false);
        win->canvasW = w;
        win->canvasH = h;
        win->widthM = widthM;
        win->aspect = float(h) / float(w);
        win->resizable = resizable;
        win->minWidthM = widthM * 0.6f;
        win->maxWidthM = widthM * 2.5f;
        win->build = std::move(build);
        return win;
    };
    Window* home = make("home", 1240, 860, 1.34f, true, BuildMain);
    home->visible = true;
    // 0.84 m for every 1000 px, as it was before it had more buttons.
    Window* dock = make("dock", kDockCanvasW, kDockCanvasH, 0.84f * kDockCanvasW / 1000.f, false, BuildDock);
    dock->showChrome = true;
    // Opens above the dock (App::UpdateDockPopup places and sizes it). Gripping it moves the dock.
    Window* popup = make("dock-popup", 560, 360, 0.47f, false, BuildDockPopup);
    popup->showChrome = false;
    popup->movable = false;
    popup->grabRedirectId = "dock";
    // The keyboard (keyboard/keyboard.h) sizes, draws and points for itself: both hands at once,
    // its own handles, and the clear space around it lets the ray through.
    Window* kb = make("keyboard", 1600, 700, 0.6f, true, nullptr);
    kb->build = [kb](Ui& ui, const Rect&) { g_app->Kb().Build(ui.R(), *kb, ui.Time()); };
    kb->zoneAt = [](Vec2 p) { return g_app->Kb().ZoneAt(p); };
    kb->twoHands = true;
    kb->showChrome = false;
    Window* stats = make("stats", 420, 740, 0.32f, false, BuildStats);
    stats->showChrome = true;
    Window* notices = make("notices", 800, 104, 0.68f, false, BuildNotices);
    notices->showChrome = false;
    notices->movable = false;
    Window* launch = make("launch", 760, 108, 0.65f, false, BuildLaunch);
    launch->showChrome = false;
    launch->movable = false;
    make("vr-overlay", 960, 166, 0.94f, false, BuildVrOverlay);
}

}  // namespace rv::screens
