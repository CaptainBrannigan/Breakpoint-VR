@rem Rebuilds dlss_mv_cs.h / dlss_copy_vs.h / dlss_copy_ps.h from dlss.hlsl (Windows SDK fxc). The headers are committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T cs_5_0 /E MotionCS /Vn g_dlssMotionCs /Fh dlss_mv_cs.h dlss.hlsl
%FXC% /nologo /O3 /T vs_5_0 /E CopyVS /Vn g_dlssCopyVs /Fh dlss_copy_vs.h dlss.hlsl
%FXC% /nologo /O3 /T ps_5_0 /E CopyPS /Vn g_dlssCopyPs /Fh dlss_copy_ps.h dlss.hlsl
