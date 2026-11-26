// Writes the SteamVR action manifest and every default binding the DLL generates, for validation
// (build_manifest_check.ps1 parses each file as JSON).
#include "../dll/vr_input.cpp"

#include <cstdio>

int main(int argc, char** argv)
{
    std::string dir = argc > 1 ? argv[1] : ".";
    using namespace bpvr::vrinput;
    bool ok = WriteTextFile(dir + "\\bpvr_actions.json", BuildManifest());
    for (const ControllerProfile& c : kProfiles)
        ok = WriteTextFile(dir + "\\" + c.fileName, BuildBindings(c)) && ok;
    std::printf(ok ? "written\n" : "write failed\n");
    return ok ? 0 : 1;
}
