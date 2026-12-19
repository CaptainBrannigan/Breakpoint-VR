#include "ui_source.h"

namespace bpai::ui {

namespace {

class Api final : public Source
{
public:
    const char* Version() override { return api::Version(); }
    api::State GetState() override { return api::GetState(); }
    std::string StatusText() override { return api::StatusText(); }
    uint64_t ChangeCounter() override { return api::ChangeCounter(); }
    bool Enabled() override { return api::Enabled(); }
    void SetEnabled(bool on) override { api::SetEnabled(on); }
    std::string SafeStartNote() override { return api::SafeStartNote(); }
    int SectionCount() override { return api::SectionCount(); }
    const char* SectionName(int index) override { return api::SectionName(index); }
    int RecordCount() override { return api::RecordCount(); }
    bool GetRecord(int index, api::RecordInfo* out) override { return api::GetRecord(index, out); }
    int FindRecord(uint64_t id) override { return api::FindRecord(id); }
    bool GetFields(uint64_t id, std::vector<api::FieldInfo>* out, std::string* error) override { return api::GetFields(id, out, error); }
    bool SetOverride(uint64_t id, const std::string& path, double value, std::string* error) override
    {
        return api::SetOverride(id, path, value, error);
    }
    bool ClearOverride(uint64_t id, const std::string& path) override { return api::ClearOverride(id, path); }
    void ClearAllOverrides() override { api::ClearAllOverrides(); }
    std::vector<api::OverrideInfo> GetOverrides() override { return api::GetOverrides(); }
    int ScaleCount() override { return api::ScaleCount(); }
    bool GetScale(int index, api::ScaleInfo* out) override { return api::GetScale(index, out); }
    bool SetScale(const char* key, double value) override { return api::SetScale(key, value); }
    void ResetAll() override { api::ResetAll(); }
    void RequestDump() override { api::RequestDump(); }
    std::string DumpNote() override { return api::DumpNote(); }
    std::string Hotkey() override { return api::Hotkey(); }
    bool SetHotkey(const std::string& text) override { return api::SetHotkey(text); }
    int LogLevel() override { return api::LogLevel(); }
    void SetLogLevel(int level) override { api::SetLogLevel(level); }
    bool VrTab() override { return api::VrTab(); }
    void SetVrTab(bool on) override { api::SetVrTab(on); }
    double MenuScale() override { return api::MenuScale(); }
    void SetMenuScale(double scale) override { api::SetMenuScale(scale); }
    bool MenuGamepad() override { return api::MenuGamepad(); }
    void SetMenuGamepad(bool on) override { api::SetMenuGamepad(on); }
    bool BlockGameInput() override { return api::BlockGameInput(); }
    void SetBlockGameInput(bool on) override { api::SetBlockGameInput(on); }
    std::string NameOfHash(uint32_t hash) override { return api::NameOfHash(hash); }
};

} // namespace

Source& ApiSource()
{
    static Api api;
    return api;
}

} // namespace bpai::ui
