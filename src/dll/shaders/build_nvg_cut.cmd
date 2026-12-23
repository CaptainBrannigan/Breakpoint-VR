@rem Rebuilds nvg_cut_*.h from nvg_cut.hlsl (Windows SDK fxc). The headers are committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T cs_5_0 /E SlotsCS /Vn g_nvgSlotsCs /Fh nvg_cut_cs.h nvg_cut.hlsl
%FXC% /nologo /O3 /T vs_5_0 /E CircleVS /Vn g_nvgCircleVs /Fh nvg_cut_vs.h nvg_cut.hlsl
%FXC% /nologo /O3 /T ps_5_0 /E CirclePS /Vn g_nvgCirclePs /Fh nvg_cut_ps.h nvg_cut.hlsl
@rem (FRAME-SEQUENTIAL, 2026-12-19: the circle round in angle in a full-frame eye -- nvgcut.cpp binds these only then)
%FXC% /nologo /O3 /T vs_5_0 /E CircleVSA /Vn g_nvgCircleVsA /Fh nvg_cut_vs_a.h nvg_cut.hlsl
%FXC% /nologo /O3 /T ps_5_0 /E CirclePSA /Vn g_nvgCirclePsA /Fh nvg_cut_ps_a.h nvg_cut.hlsl
%FXC% /nologo /O3 /T cs_5_0 /E TickCS /Vn g_nvgTickCs /Fh nvg_cut_tick_cs.h nvg_cut_tick.hlsl
%FXC% /nologo /O3 /T cs_5_0 /E ResetCS /Vn g_nvgResetCs /Fh nvg_cut_reset_cs.h nvg_cut_tick.hlsl
