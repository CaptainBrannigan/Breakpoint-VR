@rem Rebuilds scope_view_vs.h / scope_view_ps.h from scope_view.hlsl (Windows SDK fxc). The headers are committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T vs_4_0 /E VSMain /Vn g_scopeViewVs /Fh scope_view_vs.h scope_view.hlsl
%FXC% /nologo /O3 /T ps_4_0 /E PSMain /Vn g_scopeViewPs /Fh scope_view_ps.h scope_view.hlsl
@rem (SCOPE RENDER, 2026-12-24: the window's picture from our scope view's image -- scopeview.cpp binds it only then)
%FXC% /nologo /O3 /T ps_4_0 /E PSScopeRender /Vn g_scopeViewRenderPs /Fh scope_view_render_ps.h scope_view.hlsl
