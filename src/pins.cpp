#include "pins.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace atrium {

namespace {

const char* PinsPath()
{
    const char* home = std::getenv("HOME");
    if (!home)
        return nullptr;
    static std::string path;
    if (path.empty())
        path = std::string(home) + "/.config/atrium-shell/dock-pins";
    return path.c_str();
}

} // namespace

std::vector<std::string> LoadPins()
{
    std::vector<std::string> out;
    const char* path = PinsPath();
    if (!path)
        return out;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line))
    {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (!line.empty())
            out.push_back(line);
    }
    return out;
}

bool SavePins(const std::vector<std::string>& pins)
{
    const char* path = PinsPath();
    if (!path)
        return false;
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    std::ofstream f(path, std::ios::trunc);
    if (!f)
        return false;
    for (const std::string& id : pins)
        f << id << "\n";
    return bool(f);
}

} // namespace atrium
