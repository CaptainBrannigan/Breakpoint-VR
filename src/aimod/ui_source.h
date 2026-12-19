#pragma once
// GRB AI Tuner menu: everything the menu reads and changes, behind one interface. The mod uses ApiSource() (the engine's
// thread-safe API, bpai_api.h); the offline preview (tests\ui_preview.cpp) gives the menu a fake one with made-up records,
// so every page can be drawn and clicked without the game.

#include "bpai_api.h"

#include <cstdint>
#include <string>
#include <vector>

namespace bpai::ui {

class Source
{
public:
    virtual ~Source() = default;
    virtual const char* Version() = 0;
    virtual api::State GetState() = 0;
    virtual std::string StatusText() = 0;
    virtual uint64_t ChangeCounter() = 0;
    virtual bool Enabled() = 0;
    virtual void SetEnabled(bool on) = 0;
    virtual std::string SafeStartNote() = 0;
    virtual int SectionCount() = 0;
    virtual const char* SectionName(int index) = 0;
    virtual int RecordCount() = 0;
    virtual bool GetRecord(int index, api::RecordInfo* out) = 0;
    virtual int FindRecord(uint64_t id) = 0;
    virtual bool GetFields(uint64_t id, std::vector<api::FieldInfo>* out, std::string* error) = 0;
    virtual bool SetOverride(uint64_t id, const std::string& path, double value, std::string* error) = 0;
    virtual bool ClearOverride(uint64_t id, const std::string& path) = 0;
    virtual void ClearAllOverrides() = 0;
    virtual std::vector<api::OverrideInfo> GetOverrides() = 0;
    virtual int ScaleCount() = 0;
    virtual bool GetScale(int index, api::ScaleInfo* out) = 0;
    virtual bool SetScale(const char* key, double value) = 0;
    virtual void ResetAll() = 0;
    virtual void RequestDump() = 0;
    virtual std::string DumpNote() = 0;
    virtual std::string Hotkey() = 0;
    virtual bool SetHotkey(const std::string& text) = 0;
    virtual int LogLevel() = 0;
    virtual void SetLogLevel(int level) = 0;
    virtual bool VrTab() = 0;
    virtual void SetVrTab(bool on) = 0;
    virtual double MenuScale() = 0;
    virtual void SetMenuScale(double scale) = 0;
    virtual bool MenuGamepad() = 0;
    virtual void SetMenuGamepad(bool on) = 0;
    virtual bool BlockGameInput() = 0;
    virtual void SetBlockGameInput(bool on) = 0;
    virtual std::string NameOfHash(uint32_t hash) = 0;
};

// The engine (bpai::api).
Source& ApiSource();

} // namespace bpai::ui
