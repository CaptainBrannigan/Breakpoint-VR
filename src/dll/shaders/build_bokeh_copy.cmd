@rem Rebuilds bokeh_copy_ps.h from bokeh_copy.hlsl (Windows SDK fxc). The header is committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T ps_4_0 /E PSMain /Vn g_bokehCopyPs /Fh bokeh_copy_ps.h bokeh_copy.hlsl
