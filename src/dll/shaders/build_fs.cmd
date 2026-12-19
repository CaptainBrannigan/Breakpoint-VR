@rem Rebuilds the frame synthesis compute shaders from fs.hlsl (Windows SDK fxc). The headers are committed.
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
%FXC% /nologo /O3 /T cs_5_0 /E FsCaptureCS /Vn g_fsCaptureCs /Fh fs_capture_cs.h fs.hlsl
%FXC% /nologo /O3 /T cs_5_0 /E FsCapturePackedCS /Vn g_fsCapturePackedCs /Fh fs_capture_packed_cs.h fs.hlsl
%FXC% /nologo /O3 /T cs_5_0 /E FsUnpackPackedCS /Vn g_fsUnpackCs /Fh fs_unpack_cs.h fs.hlsl
%FXC% /nologo /O3 /T cs_5_0 /E FsSynthCS /Vn g_fsSynthCs /Fh fs_synth_cs.h fs.hlsl
%FXC% /nologo /O3 /T cs_5_0 /E FsAlphaStatsCS /Vn g_fsAlphaCs /Fh fs_alpha_cs.h fs.hlsl
