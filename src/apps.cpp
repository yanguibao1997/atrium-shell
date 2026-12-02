#include "apps.h"

#include <dirent.h>
#include <png.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace atrium {

namespace {

struct ActionGroup {
    std::string key, name, exec;
};

struct DesktopFile {
    std::string name, exec, icon, type, startupClass;
    bool hidden = false, noDisplay = false;
    bool terminal = false;
    // [Desktop Action] groups, and the Actions= key naming them in order.
    std::vector<ActionGroup> actionGroups;
    std::vector<std::string> actionOrder;
};

bool ReadFile(const std::string& path, std::string* out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

// Parses the [Desktop Entry] group plus the [Desktop Action] groups (the
// right-click "tasks" the freedesktop spec defines — the equivalent of what
// Atrium shows from the Windows jump list).
DesktopFile ParseDesktop(const std::string& text)
{
    DesktopFile d;
    std::istringstream in(text);
    std::string line;
    int inEntry = -1; // 0 = main group, else index into actionGroups+1; -1 = none
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        if (line[0] == '[')
        {
            const auto close = line.find(']');
            const std::string group =
                close == std::string::npos ? std::string() : line.substr(1, close - 1);
            if (group == "Desktop Entry")
                inEntry = 0;
            else if (group.rfind("Desktop Action ", 0) == 0)
            {
                inEntry = int(d.actionGroups.size()) + 1;
                d.actionGroups.push_back({group.substr(15), {}});
            }
            else
                inEntry = -1;
            continue;
        }
        if (inEntry < 0)
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        if (inEntry == 0)
        {
            if (key == "Name" && d.name.empty())
                d.name = val;
            else if (key == "Exec")
                d.exec = val;
            else if (key == "Icon")
                d.icon = val;
            else if (key == "Type")
                d.type = val;
            else if (key == "Hidden")
                d.hidden = (val == "true");
            else if (key == "NoDisplay")
                d.noDisplay = (val == "true");
            else if (key == "Terminal")
                d.terminal = (val == "true");
            else if (key == "StartupWMClass")
                d.startupClass = val;
            else if (key == "Actions")
            {
                d.actionOrder.clear();
                size_t begin = 0;
                while (begin <= val.size())
                {
                    size_t semi = val.find(';', begin);
                    if (semi == std::string::npos)
                        semi = val.size();
                    if (semi > begin)
                        d.actionOrder.push_back(val.substr(begin, semi - begin));
                    begin = semi + 1;
                }
            }
        }
        else
        {
            auto& g = d.actionGroups[size_t(inEntry - 1)];
            if (key == "Name" && g.name.empty())
                g.name = val;
            else if (key == "Exec" && g.exec.empty())
                g.exec = val;
        }
    }
    return d;
}

const int kSizes[] = {512, 256, 192, 128, 96, 64, 48, 32, 24, 22, 16};

std::vector<std::string> IconRoots()
{
    std::vector<std::string> roots;
    if (const char* home = std::getenv("HOME"))
        roots.push_back(std::string(home) + "/.local/share/icons");
    roots.push_back("/usr/share/icons");
    roots.push_back("/usr/local/share/icons");
    return roots;
}

} // namespace

std::string ResolveIcon(const std::string& name, int px)
{
    if (name.empty())
        return {};
    // An absolute path is the icon.
    if (name[0] == '/')
    {
        std::ifstream f(name);
        if (f)
            return name;
    }

    // Rank sizes by distance to what we want, preferring >= px.
    std::vector<int> order(std::begin(kSizes), std::end(kSizes));
    std::stable_sort(order.begin(), order.end(), [px](int a, int b) {
        const int da = a >= px ? a - px : (px - a) * 2;
        const int db = b >= px ? b - px : (px - b) * 2;
        return da < db;
    });

    for (const auto& root : IconRoots())
    {
        for (int size : order)
        {
            const std::string p = root + "/hicolor/" + std::to_string(size) + "x" +
                                  std::to_string(size) + "/apps/" + name + ".png";
            std::ifstream f(p);
            if (f)
                return p;
        }
        // Scalable SVGs exist but need an SVG rasteriser; skip for now.
        const std::string scalable = root + "/hicolor/scalable/apps/" + name + ".svg";
        std::ifstream f(scalable);
        if (f)
            return scalable; // caller will fail cleanly and fall back
    }
    // Last resort: pixmaps.
    const std::string pixmap = "/usr/share/pixmaps/" + name + ".png";
    std::ifstream f(pixmap);
    if (f)
        return pixmap;
    return {};
}

bool LoadIconSquare(const std::string& path, int side, std::vector<uint8_t>* out)
{
    out->assign(size_t(side) * side * 4, 0);
    if (path.size() < 4 || path.compare(path.size() - 4, 4, ".png") != 0)
        return false;

    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp)
        return false;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png)
    {
        fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info)
    {
        png_destroy_read_struct(&png, nullptr, nullptr);
        fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png)))
    {
        png_destroy_read_struct(&png, &info, nullptr);
        fclose(fp);
        return false;
    }
    png_init_io(png, fp);
    png_read_info(png, info);
    const png_uint_32 w = png_get_image_width(png, info);
    const png_uint_32 h = png_get_image_height(png, info);
    const int colorType = png_get_color_type(png, info);
    const int bitDepth = png_get_bit_depth(png, info);

    if (bitDepth == 16)
        png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8)
        png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_RGB || colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_PALETTE)
        png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);
    const size_t rowBytes = png_get_rowbytes(png, info);
    std::vector<uint8_t> src(rowBytes * h);
    std::vector<png_bytep> rows(h);
    for (png_uint_32 y = 0; y < h; ++y)
        rows[y] = src.data() + y * rowBytes;
    png_read_image(png, rows.data());
    png_read_end(png, nullptr);
    png_destroy_read_struct(&png, &info, nullptr);
    fclose(fp);

    // Scale so the shorter side fits `side` (square icons stay square), then
    // centre. Box filter for downscale, nearest for upscale.
    const bool fitsW = w >= h;
    const int srcSide = int(fitsW ? h : w);
    const float scale = float(side) / float(srcSide);
    const int dstW = std::max(1, int(w * scale + 0.5f));
    const int dstH = std::max(1, int(h * scale + 0.5f));
    const int offX = (side - dstW) / 2, offY = (side - dstH) / 2;

    for (int dy = 0; dy < std::min(dstH, side); ++dy)
    {
        const int sy = std::min(int(h) - 1, int(dy / scale));
        for (int dx = 0; dx < std::min(dstW, side); ++dx)
        {
            const int sx = std::min(int(w) - 1, int(dx / scale));
            const uint8_t* s = src.data() + sy * rowBytes + sx * 4;
            const int tx = offX + dx, ty = offY + dy;
            if (tx < 0 || ty < 0 || tx >= side || ty >= side)
                continue;
            uint8_t* d = out->data() + (size_t(ty) * side + tx) * 4;
            const int a = s[3];
            // Premultiply (the compositor and our blend expect premultiplied).
            d[0] = uint8_t(s[0] * a / 255);
            d[1] = uint8_t(s[1] * a / 255);
            d[2] = uint8_t(s[2] * a / 255);
            d[3] = uint8_t(a);
        }
    }
    out->shrink_to_fit();
    return true;
}

std::vector<AppIcon> LoadDesktopApps(int iconPx)
{
    std::set<std::string> seen;
    std::vector<AppIcon> apps;
    std::vector<std::string> dirs;
    if (const char* home = std::getenv("HOME"))
        dirs.push_back(std::string(home) + "/.local/share/applications");
    dirs.push_back("/usr/share/applications");
    dirs.push_back("/usr/local/share/applications");

    for (const auto& dir : dirs)
    {
        DIR* dp = opendir(dir.c_str());
        if (!dp)
            continue;
        std::vector<std::string> files;
        while (dirent* e = readdir(dp))
        {
            const std::string n = e->d_name;
            if (n.size() > 8 && n.compare(n.size() - 8, 8, ".desktop") == 0)
                files.push_back(n);
        }
        closedir(dp);
        std::sort(files.begin(), files.end());

        for (const auto& file : files)
        {
            if (!seen.insert(file).second)
                continue; // a user copy shadows the system one
            std::string text;
            if (!ReadFile(dir + "/" + file, &text))
                continue;
            DesktopFile d = ParseDesktop(text);
            if (d.hidden || d.noDisplay || d.type != "Application" || d.name.empty())
                continue;
            if (d.exec.empty())
                continue;

            AppIcon app;
            app.name = d.name;
            app.exec = d.exec;
            app.startupClass = d.startupClass;
            // The desktop entry ID: the file's own name. Per the freedesktop
            // spec a window's WM_CLASS names its entry this way when the entry
            // has no StartupWMClass (feishu's launched by a wrapper script,
            // for instance, so neither its Exec nor its class match).
            app.desktopId = file.substr(0, file.size() - 8);
            app.iconPath = ResolveIcon(d.icon, iconPx);
            app.width = app.height = iconPx;
            if (!app.iconPath.empty())
                LoadIconSquare(app.iconPath, iconPx, &app.rgba);
            // The entry's actions, in its own Actions= order; an action that
            // is listed but not defined (or lacks a name or Exec) is skipped.
            for (const std::string& want : d.actionOrder)
                for (const ActionGroup& g : d.actionGroups)
                    if (g.key == want && !g.name.empty() && !g.exec.empty())
                        app.actions.push_back({g.name, g.exec});
            apps.push_back(std::move(app));
        }
    }
    printf("[apps] %zu entries\n", apps.size());
    return apps;
}

} // namespace atrium
