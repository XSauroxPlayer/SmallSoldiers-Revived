# Capture OutputDebugString output system-wide (DBWIN protocol) for N seconds into a file.
import ctypes, ctypes.wintypes as wt, sys, time, struct
k = ctypes.WinDLL('kernel32', use_last_error=True)
k.CreateEventW.restype = wt.HANDLE
k.CreateFileMappingW.restype = wt.HANDLE
k.MapViewOfFile.restype = ctypes.c_void_p
k.MapViewOfFile.argtypes = [wt.HANDLE, wt.DWORD, wt.DWORD, wt.DWORD, ctypes.c_size_t]
out = open(sys.argv[1], 'w', encoding='utf-8', errors='replace')
dur = float(sys.argv[2])
ready = k.CreateEventW(None, False, False, "DBWIN_BUFFER_READY")
data = k.CreateEventW(None, False, False, "DBWIN_DATA_READY")
mapping = k.CreateFileMappingW(wt.HANDLE(-1), None, 4, 0, 4096, "DBWIN_BUFFER")
view = k.MapViewOfFile(mapping, 4, 0, 0, 4096)
if not (ready and data and mapping and view):
    print("setup failed", ctypes.get_last_error()); sys.exit(1)
end = time.time() + dur
k.SetEvent(ready)
while time.time() < end:
    if k.WaitForSingleObject(data, 200) == 0:
        raw = ctypes.string_at(view, 4096)
        pid = struct.unpack('<I', raw[:4])[0]
        msg = raw[4:].split(b'\0', 1)[0].decode('latin-1')
        out.write("%.3f [%d] %s\n" % (time.time(), pid, msg.rstrip('\r\n'))); out.flush()
        k.SetEvent(ready)
print("done")
