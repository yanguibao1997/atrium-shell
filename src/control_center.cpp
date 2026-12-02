#include "control_center.h"
#include "ccicon.h"
#include "launch.h"

#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace atrium {

namespace {

using cc::kAppRowH, cc::kFooter, cc::kGap, cc::kHeader, cc::kMaxApps, cc::kMaxOutputs, cc::kMaxRows,
    cc::kModR, cc::kModuleH, cc::kPad, cc::kRadius, cc::kRowH, cc::kSection, cc::kSliderH, cc::kTopH,
    cc::kW;

// The ink tones follow the glass behind the panel (Theme::For): light ink is
// white at the reference's alphas, dark ink is 0x111317 premultiplied. The
// flag is copied from the model at BuildFrame's entry so every Grey() during
// the build picks the right tone.
bool g_darkInk = false;

// Premultiplied ink or wash at alpha a, as bytes (A<<24|B<<16|G<<8|R).
uint32_t Grey(float a)
{
    const uint32_t al = uint32_t(std::lround(std::clamp(a, 0.f, 1.f) * 255.f));
    if (!g_darkInk)
        return al << 24 | al << 16 | al << 8 | al;
    auto pm = [al](float c) {
        return uint32_t(std::lround(c * float(al)));
    };
    return al << 24 | pm(0x17 / 255.f) << 16 | pm(0x13 / 255.f) << 8 | pm(0x11 / 255.f);
}

// macOS accent blue, premultiplied.
uint32_t Accent(float a = 0.95f)
{
    const uint32_t r = uint32_t(std::lround(10.f / 255.f * a * 255.f));
    const uint32_t g = uint32_t(std::lround(132.f / 255.f * a * 255.f));
    const uint32_t b = uint32_t(std::lround(255.f / 255.f * a * 255.f));
    const uint32_t al = uint32_t(std::lround(a * 255.f));
    return al << 24 | b << 16 | g << 8 | r;
}

#define kText Grey(0.96f)
#define kSub Grey(0.76f)
#define kFaint Grey(0.56f)

// The theme's wash strengths the reference uses (Theme::For); the wash colour
// itself flips inside Grey().
constexpr float kHover = 0.20f, kPress = 0.28f, kDivider = 0.24f;

// Scales a premultiplied colour (for the content's fade during a page swap).
uint32_t ScalePm(uint32_t c, float k)
{
    if (k >= 0.999f)
        return c;
    auto ch = [&](int shift) {
        return uint32_t(std::lround(float((c >> shift) & 255) * std::clamp(k, 0.f, 1.f))) << shift;
    };
    return ch(0) | ch(8) | ch(16) | ch(24);
}

std::string Run(const char* cmd)
{
    // The parsers match the tools' English field names; a localised desktop
    // (zh_CN) prints 名称/音量/静音 otherwise.
    std::string full = "LC_ALL=C ";
    full += cmd;
    FILE* f = popen(full.c_str(), "r");
    if (!f)
        return {};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        out.append(buf, n);
    pclose(f); // the SIGCHLD reaper may take the child first; the output is what matters
    return out;
}

// Splits a ":" separated nmcli line into fields (escaped colons respected).
std::vector<std::string> SplitNmcli(const std::string& line)
{
    std::vector<std::string> fields;
    std::string cur;
    for (size_t i = 0; i < line.size(); ++i)
    {
        if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == ':')
        {
            cur += "\x01"; // placeholder for a real colon
            ++i;
        }
        else if (line[i] == ':')
        {
            fields.push_back(cur);
            cur.clear();
        }
        else
            cur.push_back(line[i]);
    }
    fields.push_back(cur);
    for (std::string& f : fields)
        std::replace(f.begin(), f.end(), '\x01', ':');
    return fields;
}

// A shell-quoted value (names carry apostrophes more often than not).
std::string Sq(const std::string& s)
{
    std::string r = "'";
    for (char c : s)
    {
        if (c == '\'')
            r += "'\\''";
        else
            r.push_back(c);
    }
    r += "'";
    return r;
}

// First "NN%" in a pactl volume line.
int ParsePct(const std::string& s)
{
    const size_t p = s.find('%');
    if (p == std::string::npos || p == 0 || !isdigit((unsigned char)s[p - 1]))
        return -1;
    size_t b = p;
    while (b > 0 && isdigit((unsigned char)s[b - 1]))
        --b;
    return atoi(s.substr(b, p - b).c_str());
}

} // namespace

// --- lifecycle --------------------------------------------------------------

ControlCenterModel::~ControlCenterModel()
{
    {
        std::lock_guard lk(lock_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable())
        worker_.join();
}

void ControlCenterModel::Post(std::function<void()> task, std::string key)
{
    {
        std::lock_guard lk(lock_);
        if (stop_)
            return;
        if (!worker_.joinable())
            worker_ = std::thread([this] {
                for (;;)
                {
                    std::function<void()> fn;
                    {
                        std::unique_lock qlk(lock_);
                        cv_.wait(qlk, [this] { return stop_ || !tasks_.empty(); });
                        if (stop_)
                            break;
                        fn = std::move(tasks_.front().second);
                        tasks_.pop_front();
                    }
                    fn();
                }
            });
        if (!key.empty())
            std::erase_if(tasks_, [&key](const auto& e) { return e.first == key; });
        tasks_.emplace_back(std::move(key), std::move(task));
    }
    cv_.notify_one();
}

void ControlCenterModel::PostResult(std::function<void()> fn)
{
    std::lock_guard lk(resultLock_);
    results_.push_back(std::move(fn));
}

void ControlCenterModel::TakeResults()
{
    std::vector<std::function<void()>> taken;
    {
        std::lock_guard lk(resultLock_);
        taken.swap(results_);
    }
    for (auto& fn : taken)
        fn();
}

// --- readings ---------------------------------------------------------------

void ControlCenterModel::ReadAll()
{
    Post([this] {
        RadioState r;
        std::string out = Run("nmcli radio wifi 2>/dev/null");
        if (!out.empty())
        {
            r.wifiPresent = true;
            r.wifiOn = out.find("enabled") != std::string::npos;
        }
        out = Run("nmcli -t -f NAME,TYPE,STATE connection show --active 2>/dev/null");
        for (size_t i = 0; i < out.size();)
        {
            const size_t e = out.find('\n', i);
            const std::string line = out.substr(i, e == std::string::npos ? e : e - i);
            i = e == std::string::npos ? out.size() : e + 1;
            const auto f = SplitNmcli(line);
            if (f.size() >= 3 && f[1] == "802-11-wireless" && f[2] == "activated")
                r.wifiSsid = f[0];
        }
        out = Run("bluetoothctl show 2>/dev/null");
        if (out.find("No default controller") == std::string::npos && !out.empty())
        {
            r.btPresent = true;
            r.btOn = out.find("Powered: yes") != std::string::npos;
        }
        // Battery first, then an AC line (the desktop's case).
        if (DIR* d = opendir("/sys/class/power_supply"))
        {
            while (dirent* e = readdir(d))
            {
                const std::string name = e->d_name;
                if (name.rfind("BAT", 0) == 0)
                {
                    std::ifstream cap("/sys/class/power_supply/" + name + "/capacity");
                    int pct = -1;
                    cap >> pct;
                    if (pct >= 0)
                    {
                        r.batteryPct = pct;
                        std::ifstream st("/sys/class/power_supply/" + name + "/status");
                        std::string s;
                        st >> s;
                        r.batteryCharging = s == "Charging";
                        break;
                    }
                }
            }
            closedir(d);
        }
        // Brightness: the first backlight device; adjustable only if writable.
        if (DIR* d = opendir("/sys/class/backlight"))
        {
            while (dirent* e = readdir(d))
            {
                const std::string name = e->d_name;
                if (name[0] == '.')
                    continue;
                const std::string base = "/sys/class/backlight/" + name;
                std::ifstream cur(base + "/actual_brightness"), max(base + "/max_brightness");
                int c = -1, m = -1;
                cur >> c;
                max >> m;
                if (c >= 0 && m > 0)
                {
                    const int pct = int(std::lround(100.f * c / m));
                    r.brightness = access((base + "/actual_brightness").c_str(), W_OK) == 0
                                       ? std::clamp(pct, 0, 100)
                                       : -1;
                    break;
                }
            }
            closedir(d);
        }
        out = Run("gsettings get org.gnome.desktop.interface color-scheme 2>/dev/null");
        if (!out.empty() && out.find("No such") == std::string::npos)
            r.darkOn = out.find("prefer-dark") != std::string::npos;
        r.read = true;
        PostResult([this, r] {
            radios_ = r;
            ++gen_;
        });
    }, "radios");
    ReadAudio();
    Scan(false);
}

void ControlCenterModel::ReadAudio()
{
    Post([this] {
        std::vector<AudioOut> outs;
        const std::string def = Run("pactl get-default-sink 2>/dev/null");
        std::string trim = def;
        while (!trim.empty() && (trim.back() == '\n' || trim.back() == ' '))
            trim.pop_back();
        // The sinks: blocks of "Sink #N" with Name/Description lines.
        std::string out = Run("pactl list sinks 2>/dev/null");
        AudioOut cur;
        bool any = false;
        auto flush = [&] {
            if (any && !cur.sink.empty())
            {
                cur.isDefault = cur.sink == trim;
                outs.push_back(cur);
            }
            any = false;
            cur = {};
        };
        for (size_t i = 0; i < out.size();)
        {
            const size_t e = out.find('\n', i);
            std::string line = out.substr(i, e == std::string::npos ? e : e - i);
            i = e == std::string::npos ? out.size() : e + 1;
            if (line.rfind("Sink #", 0) == 0)
            {
                flush();
                any = true;
                continue;
            }
            const size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            const std::string key = line.substr(0, colon), val = line.substr(colon + 1);
            if (key == "\tName")
                cur.sink = val.substr(val.find_first_not_of(' '));
            else if (key == "\tDescription")
                cur.name = val.substr(val.find_first_not_of(' '));
        }
        flush();
        std::vector<AudioApp> apps;
        out = Run("pactl list sink-inputs 2>/dev/null");
        AudioApp app;
        bool inApp = false;
        auto flushApp = [&] {
            if (inApp && app.index > 0)
                apps.push_back(app);
            inApp = false;
            app = {};
        };
        for (size_t i = 0; i < out.size();)
        {
            const size_t e = out.find('\n', i);
            std::string line = out.substr(i, e == std::string::npos ? e : e - i);
            i = e == std::string::npos ? out.size() : e + 1;
            if (line.rfind("Sink Input #", 0) == 0)
            {
                flushApp();
                inApp = true;
                app.index = atoi(line.c_str() + 12);
                app.volume = 100;
                continue;
            }
            if (!inApp)
                continue;
            if (line.find("application.name") != std::string::npos)
            {
                const size_t q1 = line.find('"'), q2 = line.rfind('"');
                if (q1 != std::string::npos && q2 > q1)
                    app.name = line.substr(q1 + 1, q2 - q1 - 1);
            }
            else if (line.rfind("\tVolume:", 0) == 0 && app.volume == 100)
            {
                const int pct = ParsePct(line);
                if (pct >= 0)
                    app.volume = pct;
            }
            else if (line.rfind("\tMute:", 0) == 0)
                app.muted = line.find("yes") != std::string::npos;
        }
        flushApp();
        const int vol = ParsePct(Run("pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null"));
        const bool muted = Run("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null").find("yes") !=
                           std::string::npos;
        PostResult([this, outs = std::move(outs), apps = std::move(apps), vol, muted] mutable {
            // While a default-output switch is in flight the read may still
            // show the old default: keep the intent's pick on screen until the
            // system confirms it, then drop the intent.
            std::string natDef;
            for (const AudioOut& o : outs)
                if (o.isDefault)
                    natDef = o.sink;
            if (!outputIntent_.empty())
            {
                for (AudioOut& o : outs)
                    o.isDefault = o.sink == outputIntent_;
                if (natDef == outputIntent_)
                    outputIntent_.clear();
            }
            outs_ = std::move(outs);
            apps_ = std::move(apps);
            audioPresent_ = !outs_.empty();
            // A drag holds the truth: mid-drag reads are stale by a frame.
            if (vol >= 0 && dragging_.empty())
                volume_ = vol;
            muted_ = muted;
            audioRead_ = true;
            ++gen_;
        });
    }, "audio");
}

void ControlCenterModel::Scan(bool rescan)
{
    scanning_ = true;
    ++gen_;
    Post([this, rescan] {
        if (rescan)
            Run("nmcli device wifi rescan 2>/dev/null");
        if (rescan)
            usleep(1300000); // the scan needs a beat before the list is fuller
        std::string out = Run("nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY device wifi list 2>/dev/null");
        std::vector<Net> nets;
        const std::string active = radios_.wifiSsid;
        for (size_t i = 0; i < out.size();)
        {
            const size_t e = out.find('\n', i);
            const std::string line = out.substr(i, e == std::string::npos ? e : e - i);
            i = e == std::string::npos ? out.size() : e + 1;
            const auto f = SplitNmcli(line);
            if (f.size() < 4 || f[1].empty())
                continue;
            Net n;
            n.ssid = f[1];
            n.signal = atoi(f[2].c_str());
            n.secured = !f[3].empty() && f[3] != "--";
            n.connected = n.ssid == active;
            nets.push_back(std::move(n));
        }
        // A network with a saved profile reconnects without a password.
        out = Run("nmcli -t -f NAME,TYPE connection show 2>/dev/null");
        for (size_t i = 0; i < out.size();)
        {
            const size_t e = out.find('\n', i);
            const std::string line = out.substr(i, e == std::string::npos ? e : e - i);
            i = e == std::string::npos ? out.size() : e + 1;
            const auto f = SplitNmcli(line);
            if (f.size() >= 2 && f[1] == "802-11-wireless")
                for (Net& n : nets)
                    n.saved = n.saved || n.ssid == f[0];
        }
        PostResult([this, nets = std::move(nets)] {
            nets_ = std::move(nets);
            netsRead_ = scanned_ = true;
            scanning_ = false;
            ++gen_;
        });
    }, "scan");
}

void ControlCenterModel::ReadBtDevices()
{
    Post([this] {
        std::vector<BtDev> devs;
        const std::string out = Run("bluetoothctl devices Paired 2>/dev/null");
        for (size_t i = 0; i < out.size();)
        {
            const size_t e = out.find('\n', i);
            const std::string line = out.substr(i, e == std::string::npos ? e : e - i);
            i = e == std::string::npos ? out.size() : e + 1;
            // "Device AA:BB.. Name"
            if (line.rfind("Device ", 0) != 0)
                continue;
            const size_t sp = line.find(' ', 7);
            if (sp == std::string::npos)
                continue;
            BtDev d;
            d.mac = line.substr(7, sp - 7);
            d.name = line.substr(sp + 1);
            d.connected = Run(("bluetoothctl info " + Sq(d.mac) + " 2>/dev/null").c_str())
                              .find("Connected: yes") != std::string::npos;
            devs.push_back(std::move(d));
        }
        PostResult([this, devs = std::move(devs)] {
            btDevs_ = std::move(devs);
            btDevsRead_ = true;
            ++gen_;
        });
    }, "btdevs");
}

// --- the system writes --------------------------------------------------------

template <typename F> void ControlCenterModel::Write(std::string cmd, F&& after)
{
    Post([this, cmd = std::move(cmd), after = std::move(after)] {
        Run(cmd.c_str());
        PostResult([this, after] { after(); });
    });
}

// --- lifecycle -----------------------------------------------------------------

void ControlCenterModel::Open(int monW, int monH, float dockTopY)
{
    monW_ = monW;
    monH_ = monH;
    x0_ = float(monW) - 16.f - kW;
    bottom_ = dockTopY - 8.f;
    visible_ = true;
    closing_ = false;
    amount_ = 0.001f;
    hover_.clear();
    pressed_.clear();
    dragging_.clear();
    page_ = Page::Main;
    pageMs_ = 0;
    shownH_ = fromH_ = toH_ = MainHeight();
    ++gen_;
    ReadAll();
}

void ControlCenterModel::Close()
{
    if (!visible_ || closing_)
        return;
    closing_ = true;
    hover_.clear();
    pressed_.clear();
    EndDrag();
}

bool ControlCenterModel::Step(double dtMs)
{
    TakeResults();
    if (visible_)
    {
        if (closing_)
        {
            amount_ -= dtMs / 200.0;
            if (amount_ <= 0)
            {
                amount_ = 0;
                visible_ = closing_ = false;
                return false;
            }
        }
        else
            amount_ = std::min(amount_ + dtMs / 200.0, 1.0);
        clock_ += dtMs;
        // The glass glides to the page's height (Atrium kPageMs).
        const float target = page_ == Page::Main ? MainHeight() : PageHeight(page_);
        if (target != toH_)
        {
            fromH_ = shownH_;
            toH_ = target;
            pageMs_ = clock_;
        }
        const double he = pageMs_ > 0 ? std::min(1.0, (clock_ - pageMs_) / cc::kPageMs) : 1.0;
        const double e = he * he * (3 - 2 * he); // smoothstep, as motion::EaseOut reads
        shownH_ = fromH_ + (toH_ - fromH_) * float(e);
        BuildFrame();
    }
    return visible_;
}

float ControlCenterModel::PageFade() const
{
    if (pageMs_ <= 0)
        return 1;
    const double t = std::min(1.0, (clock_ - pageMs_) / cc::kPageMs);
    return float(t * t * (3 - 2 * t));
}

// --- geometry -------------------------------------------------------------------

float ControlCenterModel::MainHeight() const
{
    const size_t rows = (2 + 1) / 2; // the modules: stage + dark mode, one row
    return kTopH + kGap + float(rows) * (kModuleH + kGap) + kSliderH + kGap + kSliderH;
}

float ControlCenterModel::PageHeight(Page page) const
{
    if (page == Page::Sound)
    {
        const int outs = std::clamp(int(outs_.size()), 1, kMaxOutputs);
        const int apps = std::clamp(int(apps_.size()), 1, kMaxApps);
        return kHeader + float(outs) * kRowH + kSection + float(apps) * kAppRowH + kFooter + 6;
    }
    if (page == Page::Wifi)
    {
        const bool off = radios_.read && !radios_.wifiOn;
        const int rows = off || nets_.empty() ? 1 : std::clamp(int(nets_.size()), 1, kMaxRows);
        return kHeader + float(rows) * kRowH + kFooter + 6;
    }
    const bool off = radios_.read && (!radios_.btPresent || !radios_.btOn);
    const int rows = off || btDevs_.empty() ? 1 : std::clamp(int(btDevs_.size()), 1, kMaxRows);
    return kHeader + float(rows) * kRowH + kFooter + 6;
}

std::vector<ControlCenterModel::Rect> ControlCenterModel::ModuleRects() const
{
    // The modules row: stage + dark mode, two to a row.
    const float colW = (kW - kGap) / 2;
    std::vector<Rect> rects;
    for (int i = 0; i < 2; ++i)
    {
        const float left = i % 2 ? colW + kGap : 0;
        rects.push_back({left, kTopH + kGap, colW, kModuleH}); // x, y, w, h
    }
    return rects;
}

// --- drawing ---------------------------------------------------------------------

// The model builds the frame in DIP on a local canvas, then maps the sheet
// offset on. Everything the reference paints maps 1:1 onto a Draw command.
namespace {

struct Ctx
{
    ControlCenterModel* m;
    ControlCenterModel::Page page;
    std::vector<ControlCenterModel::Draw> out;
    std::vector<ControlCenterModel::Hit>* hits;
    float fade = 1;         // the content's alpha during a page swap
    float slide = 0;        // the content's horizontal slide
    std::string hover, pressed, dragging;

    bool on(const std::string& id) const { return hover == id; }
    float hv(const std::string& id) const { return hover == id ? 1.f : 0.f; }

    void glass(float l, float t, float r, float b, float radius, float fade)
    {
        out.push_back({ControlCenterModel::Draw::Kind::Glass, {l, t, r - l, b - t}, radius, 0, {},
                       0, false, 0, {}, fade});
    }
    void plate(float l, float t, float r, float b, float radius, uint32_t rgba)
    {
        if ((r - l) > 0.01f && (b - t) > 0.01f)
            out.push_back({ControlCenterModel::Draw::Kind::Plate, {l, t, r - l, b - t}, radius,
                           rgba, {}, 0, false, 0, {}, 1});
    }
    void plateA(float l, float t, float r, float b, float radius, float a)
    {
        if (a > 0.003f)
            plate(l, t, r, b, radius, Grey(a * fade));
    }
    void text(const std::string& s, float l, float t, float r, float b, float px, uint32_t rgba,
              bool bold = false, int align = 0)
    {
        out.push_back({ControlCenterModel::Draw::Kind::Text, {l, t, r - l, b - t}, 0,
                       ScalePm(rgba, fade), s, px, bold, align, {}, 1});
    }
    void icon(const std::string& key, float l, float t, float r, float b, uint32_t rgba)
    {
        out.push_back({ControlCenterModel::Draw::Kind::Icon, {l, t, r - l, b - t}, 0,
                       ScalePm(rgba, fade), {}, 0, false, 0, key, 1});
    }

    void hit(float l, float t, float r, float b, const std::string& id)
    {
        hits->push_back({{l, t, r - l, b - t}, id});
    }

    // The pill switch of the subpage headers (PaintSwitch).
    void wswitch(float l, float t, float r, float b, bool on, const std::string& id)
    {
        const float hh = (b - t) / 2;
        plateA(l, t, r, b, hh, on ? 0.95f : 0.22f + 0.08f * hv(id));
        const float x = on ? r - hh : l + hh, cy = (t + b) / 2;
        plateA(x - (hh - 2), cy - (hh - 2), x + (hh - 2), cy + (hh - 2), hh - 2, 0.12f * fade);
        plateA(x - (hh - 2.5f), cy - (hh - 2.5f), x + (hh - 2.5f), cy + (hh - 2.5f), hh - 2.5f,
               0.98f * fade);
    }

    // A subpage's header (PaintHeader): back chevron, title, optional switch.
    // Returns the switch's left edge (the rescan button sits left of it).
    float header(float cardW, const std::string& title, bool on, const std::string& toggleId)
    {
        const float cy = kHeader / 2;
        const float bl = 12, br = 44;
        plateA(bl, cy - 16, br, cy + 16, 16, kHover * (0.5f + 0.5f * hv("back")));
        icon("chev-left", bl + 8, cy - 11, br - 8, cy + 11, kText);
        hit(bl, cy - 18, br, cy + 18, "back");
        text(title, br + 10, cy - 14, cardW - 120, cy + 14, 15, kText, true);
        plateA(kPad + 4, kHeader - 0.5f, cardW - kPad - 4, kHeader + 0.5f, 0, kDivider * 0.35f * fade);
        if (toggleId.empty())
            return cardW - kPad;
        const float sl = cardW - kPad - 6 - 44, sr = cardW - kPad - 6;
        wswitch(sl, cy - 13, sr, cy + 13, on, toggleId);
        hit(sl, cy - 16, sr, cy + 16, toggleId);
        return sl;
    }

    void link(const std::string& id, const std::string& label, float l, float r, float y, int align)
    {
        const float t = y + 9, b = y + kFooter - 3;
        const float h = hv(id);
        if (h > 0.001f)
            plateA(l, t, r, b, (b - t) / 2, kHover * h);
        text(label, l + 12, t, r - 12, b, 12.5, kSub, false, align);
        hit(l, t, r, b, id);
    }
    // A slider card (PaintSlider). `enabled` false greys everything out.
    void slider(float y, const std::string& id, const std::string& title, const std::string& iconKey,
                int value, bool dim, const std::string& right, ControlCenterModel::Rect* trackOut,
                bool enabled, const std::string& morePage = {})
    {
        const float t = y, b = y + kSliderH;
        if (!enabled)
        {
            text(title, kPad, t + 8, kW - 130, t + 28, 12.5, Grey(0.40f * fade), true);
            text(right, kW - 130, t + 8, kW - kPad, t + 28, 11.5, Grey(0.40f * fade), false, 2);
            const float tl = kPad, tr = kW - kPad, tt = t + 34, tb = t + 58;
            const float th = tb - tt;
            plateA(tl, tt, tr, tb, th / 2, 0.08f);
            icon(iconKey, tl + 2, tt, tl + th + 2, tb, Grey(0.35f * fade));
            if (trackOut)
                *trackOut = {tl, tt, tr - tl, tb - tt};
            return;
        }
        text(title, kPad, t + 8, kW - 130, t + 28, 12.5, kText, true);
        const bool more = !morePage.empty();
        text(right, kW - 130, t + 8, kW - kPad - (more ? 30 : 0), t + 28, 11.5, kSub, false, 2);
        if (more)
        {
            const float cl = kW - kPad - 24, cr = kW - kPad;
            plateA(cl, t + 6, cr, t + 30, 12, 0.08f + 0.08f * hv("sound-page"));
            icon("chev-right", cl + 6, t + 11, cr - 6, t + 25, kText);
            hit(0, t, kW, t + 30, morePage);
        }
        const float tl = kPad, tr = kW - kPad, tt = t + 34, tb = t + 58;
        const float th = tb - tt, r = th / 2;
        plateA(tl, tt, tr, tb, r, 0.14f + 0.04f * (hv(id) || dragging == id ? 1.f : 0.f));
        const float k = std::clamp(value, 0, 100) / 100.f;
        const float fr = tl + th + (tr - tl - th) * k;
        plateA(tl, tt, fr, tb, r, dim ? 0.45f : 0.9f);
        // The mark sits on the fill's start; the ink reads against the fill,
        // which is near-white: dark ink there (the local glass's rule).
        icon(iconKey, tl + 2, tt, tl + th + 2, tb, Grey(0.12f));
        if (id == "slider")
            hit(tl, tt - 4, tl + th + 2, tb + 4, "mute");
        hit(tl - 4, tt - 8, tr + 4, tb + 8, id);
        if (trackOut)
            *trackOut = {tl, tt, tr - tl, tb - tt};
    }
};

// One scratch context; BuildFrame rebuilds it every frame.
Ctx ctx;

} // namespace

void ControlCenterModel::BuildFrame()
{
    g_darkInk = darkInk_; // the tones follow the glass for this build
    draw_.clear();
    hits_.clear();
    const float e = PageFade();
    const bool transitioning = pageMs_ > 0 && e < 0.999f;
    const float offX = x0_, offY = bottom_ - shownH_;

    // The pieces of glass: the main page's set, or the subpage's card.
    auto emitGlass = [&](Page p, float fade) {
        const float modR = std::min(kRadius, kModR);
        const float colW = (kW - kGap) / 2;
        if (p == Page::Main)
        {
            ctx.glass(0, 0, colW, kTopH, modR, fade);
            ctx.glass(colW + kGap, 0, kW, (kTopH - kGap) / 2, modR, fade);
            ctx.glass(colW + kGap, (kTopH - kGap) / 2 + kGap, kW, kTopH, modR, fade);
            for (const Rect& r : ModuleRects())
                ctx.glass(r.x, r.y, r.x + r.w, r.y + r.h, modR, fade);
            float y = kTopH + kGap + kModuleH + kGap;
            ctx.glass(0, y, kW, y + kSliderH, modR, fade);
            ctx.glass(0, y + kSliderH + kGap, kW, y + 2 * kSliderH + kGap, modR, fade);
        }
        else
            ctx.glass(0, 0, kW, PageHeight(p), kRadius, fade);
    };

    ctx.m = this;
    ctx.page = page_;
    ctx.hits = &hits_;
    ctx.fade = transitioning ? e : 1;
    ctx.slide = transitioning ? (page_ == Page::Main ? -1.f : 1.f) * 18.f * (1 - e) : 0.f;
    ctx.hover = hover_;
    ctx.pressed = pressed_;
    ctx.dragging = dragging_;

    if (transitioning)
    {
        emitGlass(fromPage_, 1 - e); // the outgoing pieces fade under
        emitGlass(page_, e);         // the incoming ones over them
    }
    else
        emitGlass(page_, 1.f);

    BuildPage(page_);

    // The commands the Ctx collected become the frame; then map from the
    // page's DIP canvas to the sheet.
    draw_ = std::move(ctx.out);
    ctx.out.clear();
    for (Draw& d : draw_)
    {
        d.rect.x += offX + (d.kind == Draw::Kind::Glass ? 0 : ctx.slide);
        d.rect.y += offY;
    }
}

void ControlCenterModel::BuildPage(Page p)
{
    const float modR = std::min(kRadius, kModR);
    const float colW = (kW - kGap) / 2;

    if (p == Page::Main)
    {
        // --- connections (Wi-Fi / Bluetooth rows) ---
        auto row = [&](int i, const std::string& id, const std::string& iconKey, bool on, bool avail,
                       const std::string& title, const std::string& sub) {
            constexpr float kInset = 6, kBetween = 4;
            const float rh = (kTopH - 2 * kInset - kBetween) / 2;
            const float y0 = kInset + float(i) * (rh + kBetween), cy = y0 + rh / 2;
            const std::string pageId = id + "-page";
            const float l = kInset, r = colW - kInset;
            const float th = ctx.hv(pageId);
            if (th > 0.001f || ctx.pressed == pageId)
                ctx.plateA(l, y0, r, y0 + rh, std::max(modR - kInset, 4.f),
                           ctx.pressed == pageId ? kPress : kHover * th);
            ctx.hit(l, y0, r, y0 + rh, pageId);
            const float dl = 14, dr = 50;
            ctx.plateA(dl, cy - 18, dr, cy + 18, 18, on ? 0.95f : 0.16f + 0.08f * ctx.hv(id));
            ctx.icon(iconKey, dl + 6, cy - 12, dr - 6, cy + 12, on ? Grey(0.12f) : avail ? kText : kFaint);
            if (avail)
                ctx.hit(dl, cy - 18, dr, cy + 18, id);
            ctx.text(title, dr + 10, cy - 18, colW - 10, cy, 13.5, kText, true);
            ctx.text(sub, dr + 10, cy, colW - 10, cy + 18, 11.5, kSub);
        };
        // Wi-Fi's subtitle and icon.
        std::string wifiSub;
        int bars = 0;
        if (radios_.read && !radios_.wifiPresent)
            wifiSub = "无 Wi-Fi 适配器";
        else if (radios_.read && !radios_.wifiOn)
            wifiSub = "关";
        else if (!radios_.wifiSsid.empty())
        {
            wifiSub = radios_.wifiSsid;
            bars = 3;
            for (const Net& n : nets_)
                if (n.connected)
                    bars = n.signal > 65 ? 3 : n.signal > 35 ? 2 : 1;
        }
        else
            wifiSub = "未连接";
        const bool wifiOn = radios_.read ? radios_.wifiOn : !radios_.wifiSsid.empty();
        row(0, "wifi", "wifi:" + std::to_string(bars), wifiOn,
            !radios_.read || radios_.wifiPresent, "Wi-Fi", wifiSub);
        // Bluetooth's subtitle.
        const int connected = int(std::count_if(btDevs_.begin(), btDevs_.end(),
                                                [](const BtDev& d) { return d.connected; }));
        std::string btSub = "…";
        if (radios_.read)
            btSub = !radios_.btPresent ? "不可用"
                    : !radios_.btOn    ? "关"
                    : connected        ? "已连接 " + std::to_string(connected) + " 台设备"
                                       : "开";
        row(1, "bt", "bt", radios_.btOn, !radios_.read || radios_.btPresent, "蓝牙", btSub);

        // --- battery ---
        {
            const Rect batt{colW + kGap, 0, kW - colW - kGap, (kTopH - kGap) / 2};
            const float th = ctx.hv("battery");
            if (th > 0.001f || ctx.pressed == "battery")
                ctx.plateA(batt.x, batt.y, batt.x + batt.w, batt.y + batt.h, modR,
                           ctx.pressed == "battery" ? kPress : kHover * th);
            const float cx = batt.x + 32, cy = (batt.y + batt.y + batt.h) / 2;
            if (radios_.batteryPct >= 0)
            {
                ctx.icon("battery-bg", cx - 16, cy - 16, cx + 16, cy + 16, Grey(0.18f));
                ctx.icon("battery-fg:" + std::to_string(radios_.batteryPct), cx - 16, cy - 16, cx + 16,
                         cy + 16, radios_.batteryCharging ? Accent() : kText);
                const std::string state = radios_.batteryCharging ? "充电中" : "使用电池";
                ctx.text(std::to_string(radios_.batteryPct) + "%", cx + 24, cy - 18,
                         batt.x + batt.w - 8, cy + 1, 15, kText, true);
                ctx.text(state, cx + 24, cy + 1, batt.x + batt.w - 8, cy + 18, 11.5, kSub);
            }
            else
            {
                ctx.plateA(cx - 16, cy - 16, cx + 16, cy + 16, 16, 0.16f);
                ctx.icon("battery-bg", cx - 14, cy - 14, cx + 14, cy + 14, kText);
                ctx.text("电源", cx + 24, cy - 18, batt.x + batt.w - 8, cy + 1, 13.5, kText, true);
                ctx.text("已接电源", cx + 24, cy + 1, batt.x + batt.w - 8, cy + 18, 11.5, kSub);
            }
            ctx.hit(batt.x, batt.y, batt.x + batt.w, batt.y + batt.h, "battery");
        }

        // --- the sound card (the cast slot) ---
        {
            const Rect snd{colW + kGap, (kTopH - kGap) / 2 + kGap, kW - colW - kGap,
                           kTopH - (kTopH - kGap) / 2 - kGap};
            const float th = ctx.hv("sound-card");
            if (th > 0.001f || ctx.pressed == "sound-card")
                ctx.plateA(snd.x, snd.y, snd.x + snd.w, snd.y + snd.h, modR,
                           ctx.pressed == "sound-card" ? kPress : kHover * th);
            const float cx = snd.x + 32, cy = (snd.y + snd.y + snd.h) / 2;
            ctx.plateA(cx - 16, cy - 16, cx + 16, cy + 16, 16, 0.16f);
            const int lvl = muted_ ? 0 : volume_ < 34 ? 1 : volume_ < 67 ? 2 : 3;
            ctx.icon(muted_ || !audioPresent_ ? std::string("spk-mute") : "spk:" + std::to_string(lvl),
                     cx - 13, cy - 13, cx + 13, cy + 13, kText);
            std::string sub = "无输出设备";
            if (audioPresent_)
                sub = muted_ ? "已静音" : outs_.empty() ? "输出设备" : outs_.front().name;
            ctx.text("声音", cx + 24, cy - 18, snd.x + snd.w - 8, cy + 1, 13.5, kText, true);
            ctx.text(sub, cx + 24, cy + 1, snd.x + snd.w - 8, cy + 18, 11.5,
                     muted_ || !audioPresent_ ? kSub : Accent());
            ctx.hit(snd.x, snd.y, snd.x + snd.w, snd.y + snd.h, "sound-card");
        }

        // --- the modules: stage + dark mode ---
        const auto rects = ModuleRects();
        for (size_t i = 0; i < rects.size(); ++i)
        {
            const bool stage = i == 0;
            const std::string id = stage ? "mod:stage" : "mod:darkmode";
            const Rect& r = rects[i];
            std::optional<bool> on = stage ? std::optional<bool>(stageOn_) : radios_.darkOn;
            const bool known = stage || radios_.darkOn.has_value();
            const bool live = stage || on.has_value();
            if (live)
            {
                const float h = ctx.hv(id);
                if (h > 0.001f || ctx.pressed == id)
                    ctx.plateA(r.x, r.y, r.x + r.w, r.y + r.h, modR,
                               ctx.pressed == id ? kPress : kHover * h);
            }
            const float cx = r.x + 32, cy = (r.y + r.y + r.h) / 2;
            const bool lit = on.value_or(false);
            ctx.plateA(cx - 18, cy - 18, cx + 18, cy + 18, 18, lit ? 0.95f : 0.16f + 0.08f * (live ? ctx.hv(id) : 0.f));
            if (stage)
                ctx.icon("stage", cx - 13, cy - 13, cx + 13, cy + 13,
                         lit ? Grey(0.12f) : known ? kFaint : kText);
            else
                ctx.icon("moon", cx - 13, cy - 13, cx + 13, cy + 13,
                         lit ? Grey(0.12f) : known ? kFaint : kText);
            const std::string state = !known ? "…"
                                      : !on.has_value() ? "不可用"
                                                        : *on ? "开" : "关";
            ctx.text(stage ? "舞台管理器" : "深色模式", cx + 28, cy - 18, r.x + r.w - kPad, cy, 13.5,
                     kText, true);
            ctx.text(state, cx + 28, cy, r.x + r.w - kPad, cy + 18, 11.5, kSub);
            if (live)
                ctx.hit(r.x, r.y, r.x + r.w, r.y + r.h, id);
        }

        // --- the sliders ---
        float y = kTopH + kGap + kModuleH + kGap;
        const bool canBright = radios_.brightness >= 0;
        std::string brightText;
        if (canBright)
            brightText = std::to_string(radios_.brightness) + "%";
        else if (radios_.brightness == -1)
            brightText = "不可调节";
        ctx.slider(y, "bright", "显示器", "sun", std::max(radios_.brightness, 0), false, brightText,
                   &brightTrack_, canBright);
        y += kSliderH + kGap;
        ctx.slider(y, "slider", "声音",
                   !audioPresent_ || muted_ ? "spk-mute"
                                            : "spk:" + std::to_string(volume_ < 34 ? 1 : volume_ < 67 ? 2 : 3),
                   audioPresent_ ? volume_ : 0, muted_,
                   !audioPresent_ ? "无输出设备" : muted_ ? "已静音" : std::to_string(volume_) + "%",
                   &volumeTrack_, true, "sound-page");
        return;
    }

    // --- the Wi-Fi page ---
    if (p == Page::Wifi)
    {
        const float swLeft = ctx.header(kW, "Wi-Fi", radios_.wifiOn, "wifi");
        if (radios_.wifiOn)
        {
            const float rl = swLeft - 42, rr = swLeft - 12, cy = kHeader / 2;
            if (ctx.hv("rescan") > 0.001f)
                ctx.plateA(rl, cy - 15, rr, cy + 15, 15, kHover * ctx.hv("rescan"));
            ctx.icon("refresh", rl + 5, cy - 10, rr - 5, cy + 10, kSub);
            ctx.hit(rl, cy - 16, rr, cy + 16, "rescan");
        }
        float y = kHeader;
        const bool on = !radios_.read || radios_.wifiOn;
        auto message = [&](const std::string& s) {
            ctx.text(s, kPad, y, kW - kPad, y + kRowH, 13, kSub, false, 1);
            y += kRowH;
        };
        if (!on)
            message("Wi-Fi 已关闭");
        else if (!netsRead_ || scanning_)
            message("正在搜索网络…");
        else if (nets_.empty())
            message("未找到 Wi-Fi 网络");
        const int maxRows = std::clamp(int((PageHeight(Page::Wifi) - y - kFooter - 6) / kRowH), 1, kMaxRows);
        for (int i = 0; on && i < maxRows && i < int(nets_.size()); ++i)
        {
            const Net& n = nets_[size_t(i)];
            const float rl = kPad - 4, rr = kW - kPad + 4, rt = y + 2, rb = y + kRowH - 2;
            const std::string id = "net:" + std::to_string(i);
            const float hv = ctx.hv(id) + (n.connected && ctx.on("disconnect:" + std::to_string(i)) ? 1.f : 0.f);
            if (hv > 0.001f)
                ctx.plateA(rl, rt, rr, rb, (rb - rt) / 2, kHover * std::min(hv, 1.f));
            const float cy = (rt + rb) / 2;
            ctx.icon("wifi:" + std::to_string(n.signal > 65 ? 3 : n.signal > 35 ? 2 : 1), rl + 10,
                     cy - 12, rl + 34, cy + 12, n.connected ? Accent() : kText);
            ctx.text(n.ssid, rl + 44, rt, rr - 110, rb, 14, kText, n.connected);
            if (n.secured)
                ctx.icon("lock", rr - 112, rt + 4, rr - 92, rb - 4, kFaint);
            const float right = rr - 12;
            const std::string disId = "disconnect:" + std::to_string(i);
            if (n.connected && ctx.hv(id) > 0.05f)
            {
                ctx.plateA(right - 74, cy - 14, right, cy + 14, 14, kHover * 1.4f);
                ctx.text("断开", right - 66, cy - 10, right - 8, cy + 10, 12, kText, false, 1);
                ctx.hit(right - 78, cy - 16, right, cy + 16, disId);
            }
            else if (n.connected)
                ctx.text("已连接", right - 80, rt, right, rb, 12, Accent(), true, 2);
            else if (ctx.hv(id) > 0.05f)
            {
                const char* label = !n.saved && n.secured ? "需密码" : "连接";
                ctx.text(label, right - 90, rt, right, rb, 12, kSub, false, 2);
            }
            ctx.hit(rl, rt, rr, rb, id);
            y += kRowH;
        }
        ctx.plateA(kPad + 4, y + 2, kW - kPad - 4, y + 2.5f, 0, kDivider * 0.35f);
        ctx.link("netsettings", "打开网络设置", kPad - 4, kW - kPad + 4, y, 0);
        return;
    }

    // --- the Bluetooth page ---
    if (p == Page::Bt)
    {
        ctx.header(kW, "蓝牙", radios_.btOn, "bt");
        float y = kHeader;
        auto message = [&](const std::string& s) {
            ctx.text(s, kPad, y, kW - kPad, y + kRowH, 13, kSub, false, 1);
            y += kRowH;
        };
        if (radios_.read && !radios_.btPresent)
            message("此电脑没有蓝牙");
        else if (radios_.read && !radios_.btOn)
            message("蓝牙已关闭");
        else if (btDevs_.empty())
            message(btDevsRead_ ? "无配对设备" : "正在读取设备…");
        const int maxRows = std::clamp(int((PageHeight(Page::Bt) - y - kFooter - 6) / kRowH), 1, kMaxRows);
        for (int i = 0; radios_.btOn && i < maxRows && i < int(btDevs_.size()); ++i)
        {
            const BtDev& d = btDevs_[size_t(i)];
            const float rl = kPad - 4, rr = kW - kPad + 4, rt = y + 2, rb = y + kRowH - 2;
            const std::string id = "btd:" + std::to_string(i);
            const float hv = ctx.hv(id);
            if (hv > 0.001f)
                ctx.plateA(rl, rt, rr, rb, (rb - rt) / 2, kHover * hv);
            const float cy = (rt + rb) / 2;
            ctx.plateA(rl + 8, cy - 14, rl + 36, cy + 14, 14, d.connected ? 0.95f : 0.14f);
            ctx.icon("bt", rl + 14, cy - 10, rl + 30, cy + 10, d.connected ? Grey(0.12f) : kText);
            ctx.text(d.name, rl + 46, rt, rr - 80, rb, 13.5, kText, d.connected);
            ctx.text(d.connected ? "已连接" : "未连接", rr - 80, rt, rr - 12, rb, 12,
                     d.connected ? Accent() : kFaint, d.connected, 2);
            ctx.hit(rl, rt, rr, rb, id);
            y += kRowH;
        }
        ctx.plateA(kPad + 4, y + 2, kW - kPad - 4, y + 2.5f, 0, kDivider * 0.35f);
        ctx.link("btsettings", "打开蓝牙设置", kPad - 4, kW - kPad + 4, y, 0);
        return;
    }

    // --- the sound page ---
    {
        ctx.header(kW, "声音输出", false, {});
        float y = kHeader;
        auto message = [&](const std::string& s, float h) {
            ctx.text(s, kPad, y, kW - kPad, y + h, 13, kSub, false, 1);
            y += h;
        };
        if (outs_.empty())
            message(audioRead_ ? "无输出设备" : "正在读取…", kRowH);
        for (int i = 0; i < kMaxOutputs && i < int(outs_.size()); ++i)
        {
            const AudioOut& o = outs_[size_t(i)];
            const float rl = kPad - 4, rr = kW - kPad + 4, rt = y + 2, rb = y + kRowH - 2;
            const std::string id = "out:" + std::to_string(i);
            const float hv = ctx.hv(id);
            if (hv > 0.001f)
                ctx.plateA(rl, rt, rr, rb, (rb - rt) / 2, kHover * hv);
            const float cy = (rt + rb) / 2;
            ctx.plateA(rl + 8, cy - 14, rl + 36, cy + 14, 14, o.isDefault ? 0.95f : 0.14f);
            ctx.icon("spk:2", rl + 14, cy - 10, rl + 30, cy + 10, o.isDefault ? Grey(0.12f) : kText);
            ctx.text(o.name.empty() ? o.sink : o.name, rl + 46, rt, rr - (o.isDefault ? 60 : 12), rb,
                     13.5, kText, o.isDefault);
            if (o.isDefault)
                ctx.icon("check", rr - 34, rt + 4, rr - 14, rb - 4, kText);
            ctx.hit(rl, rt, rr, rb, id);
            y += kRowH;
        }
        ctx.plateA(kPad + 4, y + 2, kW - kPad - 4, y + 2.5f, 0, kDivider * 0.35f);
        ctx.text("音量混合器", kPad, y + 8, kW - kPad, y + kSection, 12, kSub, true);
        y += kSection;
        appTracks_.assign(apps_.size(), {0, 0, 0, 0});
        if (apps_.empty())
            message(audioRead_ ? "没有应用正在播放声音" : "正在读取…", kAppRowH);
        const int maxApps = std::clamp(int((PageHeight(Page::Sound) - y - kFooter - 6) / kAppRowH), 1, kMaxApps);
        for (int i = 0; i < maxApps && i < int(apps_.size()); ++i)
        {
            const AudioApp& a = apps_[size_t(i)];
            const float cy = y + kAppRowH / 2;
            const std::string sid = "app:" + std::to_string(i), mid = "amute:" + std::to_string(i);
            const float il = kPad, ir = kPad + 26;
            if (ctx.hv(mid) > 0.001f || ctx.pressed == mid)
                ctx.plateA(il - 4, cy - 17, ir + 4, cy + 17, 9, kHover * ctx.hv(mid));
            ctx.plateA(il, cy - 13, ir, cy + 13, 13, 0.16f);
            const std::string initial = a.name.empty() ? "?" : a.name.substr(0, 1);
            ctx.text(initial, il, cy - 10, ir, cy + 10, 12, kText, true, 1);
            if (a.muted)
                ctx.icon("spk-mute", ir - 10, cy + 1, ir + 4, cy + 15, kText);
            ctx.hit(il - 4, cy - 17, ir + 4, cy + 17, mid);
            const float left = ir + 12;
            ctx.text(a.name, left, cy - 21, kW - kPad - 44, cy - 3, 12.5,
                     a.volume > 0 && !a.muted ? kText : kSub, a.volume > 0 && !a.muted);
            ctx.text(a.muted ? "已静音" : std::to_string(a.volume) + "%", kW - kPad - 60, cy - 21,
                     kW - kPad, cy - 3, 11, kSub, false, 2);
            const float knob = 7, ty = cy + 9;
            const float tl = left + knob, tr = kW - kPad - knob;
            const float hv = ctx.hv(sid) || ctx.on(sid) ? 1.f : 0.f;
            ctx.plateA(tl, ty - 2, tr, ty + 2, 2, 0.18f + 0.04f * hv);
            const float k = std::clamp(a.volume, 0, 100) / 100.f;
            const float kx = tl + (tr - tl) * k;
            ctx.plateA(tl, ty - 2, kx, ty + 2, 2, a.muted ? 0.4f : 0.85f);
            ctx.plateA(kx - knob - 0.5f - hv, ty - knob - 0.5f - hv, kx + knob + 0.5f + hv,
                       ty + knob + 0.5f + hv, knob + 0.5f + hv, 0.16f);
            ctx.plateA(kx - knob - hv, ty - knob - hv, kx + knob + hv, ty + knob + hv, knob + hv,
                       0.98f);
            appTracks_[size_t(i)] = {tl, ty - 8, tr - tl, 16};
            ctx.hit(tl - 4, ty - 8, tr + 4, ty + 8, sid);
            y += kAppRowH;
        }
        ctx.plateA(kPad + 4, y + 2, kW - kPad - 4, y + 2.5f, 0, kDivider * 0.35f);
        ctx.link("soundsettings", "打开声音设置", kPad - 4, kW - kPad + 4, y, 0);
    }
}

// --- pointer -----------------------------------------------------------------

std::string ControlCenterModel::HitAt(float px, float py) const
{
    const float x = px - x0_, y = py - (bottom_ - shownH_);
    static const char* const kSmall[] = {"mute",      "wifi",   "bt",       "rescan",
                                         "disconnect:", "amute:", "sound-page"};
    for (const char* prefix : kSmall)
        for (const Hit& h : hits_)
            if (h.id.rfind(prefix, 0) == 0 && x >= h.r.x && x < h.r.x + h.r.w && y >= h.r.y &&
                y < h.r.y + h.r.h)
                return h.id;
    for (const Hit& h : hits_)
        if (x >= h.r.x && x < h.r.x + h.r.w && y >= h.r.y && y < h.r.y + h.r.h)
            return h.id;
    return {};
}

bool ControlCenterModel::BeginDrag(const std::string& id, float px)
{
    if (id == "bright" || id == "slider" || id.rfind("app:", 0) == 0)
    {
        dragging_ = id;
        DragAt(px);
        return true;
    }
    return false;
}

void ControlCenterModel::DragAt(float px)
{
    if (dragging_.empty())
        return;
    const float x = px - x0_;
    if (dragging_ == "bright")
    {
        if (radios_.brightness < 0 || brightTrack_.w <= 0)
            return;
        const int v = int(std::lround(std::clamp((x - brightTrack_.x) / brightTrack_.w, 0.f, 1.f) * 100));
        if (v == radios_.brightness)
            return;
        radios_.brightness = v;
        ++gen_;
        Write(("echo " + std::to_string(v) +
               " > \"$(ls /sys/class/backlight/*/actual_brightness 2>/dev/null | head -1)\"")
                  .c_str(),
              [] {});
        return;
    }
    const Rect& tr = dragging_ == "slider" ? volumeTrack_ : appTracks_[size_t(atoi(dragging_.c_str() + 4))];
    if (tr.w <= 0)
        return;
    const int v = int(std::lround(std::clamp((x - tr.x) / tr.w, 0.f, 1.f) * 100));
    if (dragging_ == "slider")
    {
        if (!audioPresent_ || v == volume_)
            return;
        volume_ = v;
        muted_ = muted_ && v == 0;
        ++gen_;
        Write(("pactl set-sink-volume @DEFAULT_SINK@ " + std::to_string(v) + "%").c_str(), [] {});
    }
    else
    {
        const int i = atoi(dragging_.c_str() + 4);
        if (i >= int(apps_.size()) || v == apps_[size_t(i)].volume)
            return;
        apps_[size_t(i)].volume = v;
        if (v > 0)
            apps_[size_t(i)].muted = false;
        ++gen_;
        Write(("pactl set-sink-input-volume " + std::to_string(apps_[size_t(i)].index) + " " +
               std::to_string(v) + "%")
                  .c_str(),
              [] {});
    }
}

void ControlCenterModel::Activate(const std::string& id)
{
    if (id == "wifi-page")
    {
        ShowPage(Page::Wifi);
        Scan(true);
        return;
    }
    if (id == "bt-page")
    {
        ShowPage(Page::Bt);
        if (radios_.btOn)
            ReadBtDevices();
        return;
    }
    if (id == "sound-page" || id == "sound-card")
    {
        ShowPage(Page::Sound);
        ReadAudio();
        return;
    }
    if (id == "back")
    {
        ShowPage(Page::Main);
        return;
    }
    if (id == "rescan")
    {
        Scan(true);
        return;
    }
    if (id == "wifi")
    {
        if (radios_.wifiPresent)
            Write(radios_.wifiOn ? "nmcli radio wifi off" : "nmcli radio wifi on",
                  [this] { ReadAll(); });
        return;
    }
    if (id == "bt")
    {
        if (radios_.btPresent)
            Write(radios_.btOn ? "bluetoothctl power off" : "bluetoothctl power on",
                  [this] { ReadAll(); });
        return;
    }
    if (id == "mute")
    {
        if (audioPresent_)
        {
            muted_ = !muted_;
            ++gen_;
            Write("pactl set-sink-mute @DEFAULT_SINK@ toggle", [this] { ReadAudio(); });
        }
        return;
    }
    if (id == "mod:stage")
    {
        stageOn_ = !stageOn_;
        ++gen_;
        return;
    }
    if (id == "mod:darkmode")
    {
        if (!radios_.darkOn.has_value() || moduleBusy_ == "dark")
            return;
        const bool want = !*radios_.darkOn;
        radios_.darkOn = want; // shown flipped at once
        moduleBusy_ = "dark";
        ++gen_;
        Write(want ? "gsettings set org.gnome.desktop.interface color-scheme 'prefer-dark'"
                   : "gsettings set org.gnome.desktop.interface color-scheme 'default'",
              [this] {
                  moduleBusy_.clear();
                  ReadAll();
              });
        return;
    }
    if (id.rfind("net:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 4);
        if (i < 0 || i >= int(nets_.size()) || nets_[size_t(i)].connected)
            return;
        const Net n = nets_[size_t(i)];
        if (!n.saved && n.secured)
            return; // needs a password; the system settings own that flow
        connectingSsid_ = n.ssid;
        ++gen_;
        Write(("nmcli device wifi connect " + Sq(n.ssid)).c_str(), [this, n] {
            connectingSsid_.clear();
            ReadAll();
            Scan(false);
        });
        return;
    }
    if (id.rfind("disconnect:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 11);
        if (i < 0 || i >= int(nets_.size()) || !nets_[size_t(i)].connected)
            return;
        const std::string ssid = nets_[size_t(i)].ssid;
        Write(("nmcli connection down " + Sq(ssid)).c_str(), [this] { ReadAll(); Scan(false); });
        return;
    }
    if (id.rfind("btd:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 4);
        if (i < 0 || i >= int(btDevs_.size()))
            return;
        const BtDev d = btDevs_[size_t(i)];
        Write((d.connected ? "bluetoothctl disconnect " : "bluetoothctl connect ") + Sq(d.mac),
              [this] { ReadBtDevices(); });
        return;
    }
    if (id.rfind("out:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 4);
        if (i < 0 || i >= int(outs_.size()) || outs_[size_t(i)].isDefault)
            return;
        for (size_t k = 0; k < outs_.size(); ++k)
            outs_[size_t(k)].isDefault = k == size_t(i);
        outputIntent_ = outs_[size_t(i)].sink;
        ++gen_;
        Write(("pactl set-default-sink " + Sq(outs_[size_t(i)].sink)).c_str(),
              [this] { ReadAudio(); });
        return;
    }
    if (id.rfind("amute:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 6);
        if (i < 0 || i >= int(apps_.size()))
            return;
        AudioApp& a = apps_[size_t(i)];
        a.muted = !a.muted;
        ++gen_;
        Write(("pactl set-sink-input-mute " + std::to_string(a.index) + " " + (a.muted ? "1" : "0"))
                  .c_str(),
              [] {});
        return;
    }
    if (id == "netsettings" || id == "btsettings" || id == "soundsettings")
    {
        Close();
        std::string err;
        if (!LaunchExec("dde-control-center", std::string(), &err))
            fprintf(stderr, "[cc] settings: %s\n", err.c_str());
        return;
    }
}

void ControlCenterModel::ShowPage(Page page)
{
    if (page == page_)
        return;
    fromPage_ = page_;
    page_ = page;
    pageMs_ = clock_;
    hover_.clear();
    pressed_.clear();
    ++gen_;
}

} // namespace atrium
