@rem Rebuilds sharpen_vs.h / sharpen_ps.h from sharpen.hlsl (Windows SDK fxc). The headers are committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T vs_4_0 /E VSMain /Vn g_sharpenVs /Fh sharpen_vs.h sharpen.hlsl
%FXC% /nologo /O3 /T ps_4_0 /E PSMain /Vn g_sharpenPs /Fh sharpen_ps.h sharpen.hlsl
