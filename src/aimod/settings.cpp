#include "settings.h"

#include "log.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace bpai::settings {

namespace {

std::string Trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

bool IEquals(const std::string& a, const char* b) { return _stricmp(a.c_str(), b) == 0; }

bool ParseDouble(const std::string& s, double* out)
{
    if (s.empty())
        return false;
    char* end = nullptr;
    const double v = strtod(s.c_str(), &end);
    if (!end || *end != '\0')
        return false;
    *out = v;
    return true;
}

struct KeyName
{
    const char* name;
    unsigned vk;
};
const KeyName kKeys[] = {
    {"Insert", VK_INSERT}, {"Delete", VK_DELETE}, {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR},
    {"PageDown", VK_NEXT}, {"Pause", VK_PAUSE}, {"ScrollLock", VK_SCROLL}, {"Backquote", VK_OEM_3}, {"Tab", VK_TAB},
    {"Numpad0", VK_NUMPAD0}, {"Numpad1", VK_NUMPAD1}, {"Numpad2", VK_NUMPAD2}, {"Numpad3", VK_NUMPAD3},
    {"Numpad4", VK_NUMPAD4}, {"Numpad5", VK_NUMPAD5}, {"Numpad6", VK_NUMPAD6}, {"Numpad7", VK_NUMPAD7},
    {"Numpad8", VK_NUMPAD8}, {"Numpad9", VK_NUMPAD9}, {"NumpadMultiply", VK_MULTIPLY}, {"NumpadAdd", VK_ADD},
    {"NumpadSubtract", VK_SUBTRACT}, {"NumpadDivide", VK_DIVIDE},
};

} // namespace

std::string Path() { return GameFolder() + "bpai_settings.ini"; }

bool ParseHotkey(const std::string& text, unsigned* vk, unsigned* mods)
{
    *vk = 0;
    *mods = 0;
    std::string rest = Trim(text);
    for (;;)
    {
        const size_t plus = rest.find('+');
        if (plus == std::string::npos)
            break;
        const std::string mod = Trim(rest.substr(0, plus));
        if (IEquals(mod, "Ctrl") || IEquals(mod, "Control"))
            *mods |= 1;
        else if (IEquals(mod, "Shift"))
            *mods |= 2;
        else if (IEquals(mod, "Alt"))
            *mods |= 4;
        else
            return false;
        rest = Trim(rest.substr(plus + 1));
    }
    if (rest.empty())
        return false;
    if (rest.size() > 2 && rest[0] == '0' && (rest[1] == 'x' || rest[1] == 'X'))
    {
        *vk = static_cast<unsigned>(strtoul(rest.c_str() + 2, nullptr, 16));
        return *vk > 0 && *vk < 0xFF;
    }
    if ((rest[0] == 'F' || rest[0] == 'f') && rest.size() <= 3 && isdigit(static_cast<unsigned char>(rest[1])))
    {
        const int n = atoi(rest.c_str() + 1);
        if (n >= 1 && n <= 24)
        {
            *vk = VK_F1 + n - 1;
            return true;
        }
        return false;
    }
    if (rest.size() == 1 && (isalnum(static_cast<unsigned char>(rest[0]))))
    {
        *vk = static_cast<unsigned>(toupper(static_cast<unsigned char>(rest[0])));
        return true;
    }
    for (const KeyName& k : kKeys)
        if (IEquals(rest, k.name))
        {
            *vk = k.vk;
            return true;
        }
    return false;
}

std::string FormatHotkey(unsigned vk, unsigned mods)
{
    std::string s;
    if (mods & 1)
        s += "Ctrl+";
    if (mods & 2)
        s += "Shift+";
    if (mods & 4)
        s += "Alt+";
    char b[16];
    if (vk >= VK_F1 && vk <= VK_F24)
        snprintf(b, sizeof(b), "F%u", vk - VK_F1 + 1);
    else if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z'))
        snprintf(b, sizeof(b), "%c", static_cast<char>(vk));
    else
    {
        snprintf(b, sizeof(b), "0x%02X", vk);
        for (const KeyName& k : kKeys)
            if (k.vk == vk)
            {
                snprintf(b, sizeof(b), "%s", k.name);
                break;
            }
    }
    return s + b;
}

Data Load(std::string* note)
{
    Data d;
    FILE* f = nullptr;
    if (fopen_s(&f, Path().c_str(), "r") != 0 || !f)
    {
        if (note)
            *note = "no bpai_settings.ini yet: defaults (master switch off)";
        return d;
    }
    std::string section;
    char buf[1024];
    int bad = 0, lines = 0;
    while (fgets(buf, sizeof(buf), f))
    {
        ++lines;
        std::string line = buf;
        const size_t semi = line.find(';');
        if (semi != std::string::npos)
            line = line.substr(0, semi);
        line = Trim(line);
        if (line.empty())
            continue;
        if (line.front() == '[' && line.back() == ']')
        {
            section = Trim(line.substr(1, line.size() - 2));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
        {
            ++bad;
            continue;
        }
        const std::string key = Trim(line.substr(0, eq)), value = Trim(line.substr(eq + 1));
        double v = 0.0;
        if (IEquals(section, "General"))
        {
            if (IEquals(key, "Enabled"))
                d.enabled = atoi(value.c_str()) != 0;
            else if (IEquals(key, "Hotkey"))
            {
                unsigned vk, mods;
                if (ParseHotkey(value, &vk, &mods))
                    d.hotkey = FormatHotkey(vk, mods);
                else
                    ++bad;
            }
            else if (IEquals(key, "LogLevel"))
                d.logLevel = std::max(0, std::min(2, atoi(value.c_str())));
            else if (IEquals(key, "VrTab"))
                d.vrTab = atoi(value.c_str()) != 0;
            else if (IEquals(key, "MenuScale"))
            {
                if (ParseDouble(value, &v) && v == v)
                    d.menuScale = std::max(kMenuScaleMin, std::min(kMenuScaleMax, v));
                else
                    ++bad;
            }
            else if (IEquals(key, "MenuGamepad"))
                d.menuGamepad = atoi(value.c_str()) != 0;
            else if (IEquals(key, "BlockGameInput"))
                d.blockGameInput = atoi(value.c_str()) != 0;
            else
                ++bad;
        }
        else if (IEquals(section, "Behaviour"))
        {
            // (2026-12-20) the Behaviour tab: the active profile and the next-profile hotkey
            if (IEquals(key, "Profile"))
                d.activeProfile = value.empty() ? d.activeProfile : value;
            else if (IEquals(key, "ProfileHotkey"))
            {
                unsigned vk, mods;
                if (IEquals(value, "None") || value.empty())
                    d.profileHotkey = "None";
                else if (ParseHotkey(value, &vk, &mods))
                    d.profileHotkey = FormatHotkey(vk, mods);
                else
                    ++bad;
            }
            else
                ++bad;
        }
        else if (section.size() > 8 && _strnicmp(section.c_str(), "Profile:", 8) == 0)
        {
            const std::string name = Trim(section.substr(8));
            if (name.empty() || !ParseDouble(value, &v))
            {
                ++bad;
                continue;
            }
            Profile* p = nullptr;
            for (Profile& e : d.profiles)
                if (_stricmp(e.name.c_str(), name.c_str()) == 0)
                    p = &e;
            if (!p)
            {
                d.profiles.push_back(Profile{name, {}});
                p = &d.profiles.back();
            }
            p->values[key] = v;
        }
        else if (IEquals(section, "Scales"))
        {
            if (ParseDouble(value, &v))
                d.scales[key] = v;
            else
                ++bad;
        }
        else if (IEquals(section, "Overrides"))
        {
            // 0x<16 hex>:<path>
            const size_t colon = key.find(':');
            Override o;
            if (colon == std::string::npos || !ParseDouble(value, &o.value))
            {
                ++bad;
                continue;
            }
            o.id = _strtoui64(key.substr(0, colon).c_str(), nullptr, 16);
            o.path = Trim(key.substr(colon + 1));
            for (char& c : o.path)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (!o.id || o.path.empty())
            {
                ++bad;
                continue;
            }
            bool replaced = false;
            for (Override& e : d.overrides)
                if (e.id == o.id && e.path == o.path)
                {
                    e.value = o.value;
                    replaced = true;
                }
            if (!replaced)
                d.overrides.push_back(o);
        }
        else
            ++bad;
    }
    fclose(f);
    if (note)
    {
        char b[240];
        snprintf(b, sizeof(b), "bpai_settings.ini: master switch %s, %d scale(s), %d override(s), %d saved behaviour profile(s)%s",
                 d.enabled ? "ON" : "off", static_cast<int>(d.scales.size()), static_cast<int>(d.overrides.size()),
                 static_cast<int>(d.profiles.size()), bad ? " (some lines not understood, ignored)" : "");
        *note = b;
    }
    return d;
}

void NormalizeScales(Data* d, const std::vector<ScaleLimit>& limits, std::vector<std::string>* notes)
{
    std::map<std::string, double> out;
    char b[256];
    for (const auto& kv : d->scales)
    {
        const ScaleLimit* lim = nullptr;
        for (const ScaleLimit& l : limits)
            if (IEquals(kv.first, l.key))
                lim = &l;
        if (!lim)
        {
            snprintf(b, sizeof(b), "bpai_settings.ini [Scales]: \"%s\" is not a scale of this version: ignored", kv.first.c_str());
            notes->push_back(b);
            continue;
        }
        double v = kv.second;
        if (!std::isfinite(v))
        {
            snprintf(b, sizeof(b), "bpai_settings.ini [Scales]: %s is not a number: back to 1", lim->key);
            notes->push_back(b);
            continue;
        }
        const double c = std::max(lim->minValue, std::min(lim->maxValue, v));
        if (c != v)
        {
            snprintf(b, sizeof(b), "bpai_settings.ini [Scales]: %s=%.6g is outside %.6g..%.6g: %.6g used", lim->key, v, lim->minValue,
                     lim->maxValue, c);
            notes->push_back(b);
        }
        if (strcmp(kv.first.c_str(), lim->key) != 0 && !out.count(lim->key))
        {
            snprintf(b, sizeof(b), "bpai_settings.ini [Scales]: \"%s\" read as %s", kv.first.c_str(), lim->key);
            notes->push_back(b);
        }
        if (std::fabs(c - 1.0) < 1e-6)
            out.erase(lim->key);
        else
            out[lim->key] = c;
    }
    d->scales.swap(out);
}

bool Save(const Data& d, const std::function<std::string(uint64_t, const std::string&)>& label, const std::vector<ProfileLine>* layout)
{
    const std::string path = Path(), tmp = path + ".tmp";
    FILE* f = nullptr;
    if (fopen_s(&f, tmp.c_str(), "w") != 0 || !f)
        return false;
    fprintf(f, "; GRB AI Tuner settings. Written by the mod: change them from its menu (in-game overlay or the SteamVR tab).\n");
    fprintf(f, "; Nothing in the game is changed while Enabled=0; turning it off puts every original value back.\n\n");
    fprintf(f, "[General]\nEnabled=%d\nHotkey=%s\nLogLevel=%d\nVrTab=%d\nMenuScale=%.6g\nMenuGamepad=%d\nBlockGameInput=%d\n\n",
            d.enabled ? 1 : 0, d.hotkey.c_str(), d.logLevel, d.vrTab ? 1 : 0, d.menuScale, d.menuGamepad ? 1 : 0, d.blockGameInput ? 1 : 0);
    fprintf(f, "[Scales]\n; 1 = the game's own values\n");
    for (const auto& kv : d.scales)
        fprintf(f, "%s=%.6g\n", kv.first.c_str(), kv.second);
    fprintf(f, "\n[Overrides]\n; <record id>:<field path>=<value>  (field paths: property hash, [index], '.' into a struct)\n");
    for (const Override& o : d.overrides)
    {
        const std::string l = label ? label(o.id, o.path) : std::string();
        fprintf(f, "0x%016llX:%s=%.9g%s%s\n", static_cast<unsigned long long>(o.id), o.path.c_str(), o.value, l.empty() ? "" : " ; ",
                l.c_str());
    }
    // (2026-12-20) the Behaviour tab
    fprintf(f, "\n[Behaviour]\n; The Behaviour tab's profile in effect, and the key that switches to the next profile (None = no key).\n");
    fprintf(f, "Profile=%s\nProfileHotkey=%s\n", d.activeProfile.c_str(), d.profileHotkey.c_str());
    for (const Profile& p : d.profiles)
    {
        fprintf(f, "\n[Profile: %s]\n; Factors: 1 = the game's value (x2 = twice). Distances in metres. Switches: 0 = as the game, 1 = on.\n",
                p.name.c_str());
        std::string heading;
        std::vector<std::string> done;
        if (layout)
            for (const ProfileLine& line : *layout)
            {
                auto it = p.values.find(line.key);
                if (it == p.values.end())
                    continue;
                if (line.heading != heading)
                {
                    heading = line.heading;
                    fprintf(f, "; -- %s --\n", heading.c_str());
                }
                fprintf(f, "%s=%.6g ; %s\n", line.key.c_str(), it->second, line.label.c_str());
                done.push_back(line.key);
            }
        for (const auto& kv : p.values)
            if (std::find(done.begin(), done.end(), kv.first) == done.end())
                fprintf(f, "%s=%.6g\n", kv.first.c_str(), kv.second);
    }
    const bool ok = fflush(f) == 0;
    fclose(f);
    if (!ok || !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileA(tmp.c_str());
        return false;
    }
    return true;
}

} // namespace bpai::settings
