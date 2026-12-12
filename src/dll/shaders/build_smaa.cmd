@rem Rebuilds smaa_*.h from smaa_passes.hlsl + third_party/smaa/SMAA.hlsl (Windows SDK fxc). The headers are committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T vs_5_0 /E EdgeVS /Vn g_smaaEdgeVs /Fh smaa_edge_vs.h smaa_passes.hlsl
%FXC% /nologo /O3 /T ps_5_0 /E EdgePS /Vn g_smaaEdgePs /Fh smaa_edge_ps.h smaa_passes.hlsl
%FXC% /nologo /O3 /T vs_5_0 /E WeightVS /Vn g_smaaWeightVs /Fh smaa_weight_vs.h smaa_passes.hlsl
%FXC% /nologo /O3 /T ps_5_0 /E WeightPS /Vn g_smaaWeightPs /Fh smaa_weight_ps.h smaa_passes.hlsl
%FXC% /nologo /O3 /T vs_5_0 /E BlendVS /Vn g_smaaBlendVs /Fh smaa_blend_vs.h smaa_passes.hlsl
%FXC% /nologo /O3 /T ps_5_0 /E BlendPS /Vn g_smaaBlendPs /Fh smaa_blend_ps.h smaa_passes.hlsl
