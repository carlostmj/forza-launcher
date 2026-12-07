using System.Runtime.InteropServices;
using System.Runtime.Versioning;

namespace Xbox360Runner;

[SupportedOSPlatform("windows")]
internal static partial class GameWindow
{
    private static nint _hwnd = nint.Zero;
    private static Thread? _uiThread;
    private static readonly ManualResetEventSlim _readyEvent = new(false);
    private static string _statusText = "Initializing Xbox 360 Runner...";
    private static string _windowTitle = "Xbox 360 Runner";
    private static ulong _stepCount = 0;
    private static uint _lastPc = 0;
    private static int _frameCount = 0;
    private static nint _runtime = nint.Zero;
    private static readonly byte[] _fbBuffer = new byte[1280 * 720 * 4];

    public static void SetRuntime(nint rt) => _runtime = rt;

    private const int WS_OVERLAPPED = 0x00000000;
    private const int WS_CAPTION = 0x00C00000;
    private const int WS_SYSMENU = 0x00080000;
    private const int WS_THICKFRAME = 0x00040000;
    private const int WS_MINIMIZEBOX = 0x00020000;
    private const int WS_MAXIMIZEBOX = 0x00010000;
    private const int WS_OVERLAPPEDWINDOW = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    private const int WS_VISIBLE = 0x10000000;
    private const int SW_SHOW = 5;

    private const uint WM_DESTROY = 0x0002;
    private const uint WM_PAINT = 0x000F;
    private const uint WM_ERASEBKGND = 0x0014;

    [StructLayout(LayoutKind.Sequential)]
    private struct RECT
    {
        public int left;
        public int top;
        public int right;
        public int bottom;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct WNDCLASSEXW
    {
        public uint cbSize;
        public uint style;
        public nint lpfnWndProc;
        public int cbClsExtra;
        public int cbWndExtra;
        public nint hInstance;
        public nint hIcon;
        public nint hCursor;
        public nint hbrBackground;
        [MarshalAs(UnmanagedType.LPWStr)]
        public string? lpszMenuName;
        [MarshalAs(UnmanagedType.LPWStr)]
        public string lpszClassName;
        public nint hIconSm;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct POINT
    {
        public int x;
        public int y;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct MSG
    {
        public nint hwnd;
        public uint message;
        public nuint wParam;
        public nint lParam;
        public uint time;
        public POINT pt;
    }

    [StructLayout(LayoutKind.Sequential)]
    private unsafe struct PAINTSTRUCT
    {
        public nint hdc;
        public int fErase;
        public RECT rcPaint;
        public int fRestore;
        public int fIncUpdate;
        public fixed byte rgbReserved[32];
    }

    private delegate nint WndProcDelegate(nint hWnd, uint msg, nuint wParam, nint lParam);
    private static readonly WndProcDelegate _wndProc = CustomWndProc;

    [DllImport("user32.dll", EntryPoint = "RegisterClassExW", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern ushort RegisterClassExW(ref WNDCLASSEXW lpwcx);

    [DllImport("user32.dll", EntryPoint = "CreateWindowExW", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern nint CreateWindowExW(
        uint dwExStyle,
        string lpClassName,
        string lpWindowName,
        uint dwStyle,
        int x,
        int y,
        int nWidth,
        int nHeight,
        nint hWndParent,
        nint hMenu,
        nint hInstance,
        nint lpParam);

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool ShowWindow(nint hWnd, int nCmdShow);

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool UpdateWindow(nint hWnd);

    [DllImport("user32.dll", EntryPoint = "GetMessageW")]
    private static extern int GetMessageW(out MSG lpMsg, nint hWnd, uint wMsgFilterMin, uint wMsgFilterMax);

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool TranslateMessage(in MSG lpMsg);

    [LibraryImport("user32.dll")]
    private static partial nint DispatchMessageW(in MSG lpMsg);

    [LibraryImport("user32.dll")]
    private static partial nint DefWindowProcW(nint hWnd, uint msg, nuint wParam, nint lParam);

    [LibraryImport("user32.dll")]
    private static partial void PostQuitMessage(int nExitCode);

    [DllImport("user32.dll", EntryPoint = "BeginPaint")]
    private static extern nint BeginPaint(nint hWnd, out PAINTSTRUCT lpPaint);

    [DllImport("user32.dll", EntryPoint = "EndPaint")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool EndPaint(nint hWnd, ref PAINTSTRUCT lpPaint);

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool InvalidateRect(nint hWnd, nint lpRect, [MarshalAs(UnmanagedType.Bool)] bool bErase);

    [DllImport("user32.dll", EntryPoint = "SetWindowTextW", CharSet = CharSet.Unicode)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetWindowTextW(nint hWnd, string lpString);

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool AdjustWindowRect(ref RECT lpRect, uint dwStyle, [MarshalAs(UnmanagedType.Bool)] bool bMenu);

    [LibraryImport("user32.dll")]
    private static partial int GetSystemMetrics(int nIndex);

    [StructLayout(LayoutKind.Sequential)]
    private struct BITMAPINFOHEADER
    {
        public uint biSize;
        public int biWidth;
        public int biHeight;
        public ushort biPlanes;
        public ushort biBitCount;
        public uint biCompression;
        public uint biSizeImage;
        public int biXPelsPerMeter;
        public int biYPelsPerMeter;
        public uint biClrUsed;
        public uint biClrImportant;
    }

    [LibraryImport("gdi32.dll")]
    private static partial int SetStretchBltMode(nint hdc, int mode);

    [LibraryImport("gdi32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool SetBrushOrgEx(nint hdc, int x, int y, nint lppt);

    [DllImport("gdi32.dll", EntryPoint = "StretchDIBits")]
    private static extern unsafe int StretchDIBits(
        nint hdc,
        int xDest, int yDest, int DestWidth, int DestHeight,
        int xSrc, int ySrc, int SrcWidth, int SrcHeight,
        byte* lpBits,
        ref BITMAPINFOHEADER lpbmi,
        uint iUsage,
        uint rop);

    [LibraryImport("kernel32.dll", EntryPoint = "GetModuleHandleW")]
    private static partial nint GetModuleHandleW(nint lpModuleName);

    [LibraryImport("user32.dll", EntryPoint = "LoadCursorW")]
    private static partial nint LoadCursorW(nint hInstance, nint lpCursorName);

    [LibraryImport("gdi32.dll")]
    private static partial nint CreateSolidBrush(uint color);

    [LibraryImport("gdi32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool DeleteObject(nint ho);

    [LibraryImport("gdi32.dll")]
    private static partial uint SetTextColor(nint hdc, uint color);

    [LibraryImport("gdi32.dll")]
    private static partial uint SetBkColor(nint hdc, uint color);

    [LibraryImport("gdi32.dll")]
    private static partial int SetBkMode(nint hdc, int mode);

    [DllImport("user32.dll", EntryPoint = "FillRect")]
    private static extern int FillRect(nint hdc, in RECT lprc, nint hbr);

    [DllImport("user32.dll", EntryPoint = "GetClientRect")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetClientRect(nint hWnd, out RECT lpRect);

    [DllImport("user32.dll", EntryPoint = "DrawTextW", CharSet = CharSet.Unicode)]
    private static extern int DrawTextW(nint hdc, string lpchText, int cchText, ref RECT lprc, uint format);

    private static nint CustomWndProc(nint hWnd, uint msg, nuint wParam, nint lParam)
    {
        switch (msg)
        {
            case WM_PAINT:
            {
                long nowMs = Environment.TickCount64;
                if (nowMs - _lastTitleUpdateMs >= 250)
                {
                    _lastTitleUpdateMs = nowMs;
                    string titleText = _frameCount > 0
                        ? $"{_windowTitle} | {_currentFps:F1} FPS"
                        : $"{_windowTitle} | {_stepCount:N0} steps | PC: 0x{_lastPc:X8}";
                    SetWindowTextW(hWnd, titleText);
                }
                nint hdc = BeginPaint(hWnd, out PAINTSTRUCT ps);
                GetClientRect(hWnd, out RECT clientRect);

                bool blitted = false;
                if (_runtime != nint.Zero && _frameCount > 0)
                {
                    unsafe
                    {
                        fixed (byte* fbPtr = _fbBuffer)
                        {
                            if (NativeCore.x360_runtime_get_framebuffer(_runtime, fbPtr, 1280, 720, out uint seq) == X360Status.Ok && seq > 0)
                            {
                                BITMAPINFOHEADER bmi = new()
                                {
                                    biSize = (uint)Marshal.SizeOf<BITMAPINFOHEADER>(),
                                    biWidth = 1280,
                                    biHeight = -720, // top-down BGRA
                                    biPlanes = 1,
                                    biBitCount = 32,
                                    biCompression = 0, // BI_RGB
                                    biSizeImage = 1280 * 720 * 4
                                };
                                int clientW = Math.Max(1, clientRect.right - clientRect.left);
                                int clientH = Math.Max(1, clientRect.bottom - clientRect.top);
                                SetStretchBltMode(hdc, 4); // HALFTONE
                                SetBrushOrgEx(hdc, 0, 0, nint.Zero);
                                StretchDIBits(hdc, 0, 0, clientW, clientH, 0, 0, 1280, 720, fbPtr, ref bmi, 0, 0x00CC0020);
                                blitted = true;
                            }
                        }
                    }
                }

                if (!blitted)
                {
                    nint bgBrush = CreateSolidBrush(0x00121010); // dark navy/black
                    FillRect(hdc, in clientRect, bgBrush);
                    DeleteObject(bgBrush);

                    SetBkMode(hdc, 1); // TRANSPARENT
                    SetTextColor(hdc, 0x00E0E0E0); // White/silver

                    RECT titleRect = new() { left = 40, top = 60, right = clientRect.right - 40, bottom = 120 };
                    DrawTextW(hdc, "FORZA HORIZON | XBOX 360 RUNNER", -1, ref titleRect, 0x00000000 /* DT_LEFT */);

                    RECT subRect = new() { left = 40, top = 110, right = clientRect.right - 40, bottom = 150 };
                    SetTextColor(hdc, 0x0000AAFF); // Gold / orange
                    DrawTextW(hdc, "Initializing Xenos GPU framebuffer...", -1, ref subRect, 0);

                    RECT statusRect = new() { left = 40, top = 200, right = clientRect.right - 40, bottom = 320 };
                    SetTextColor(hdc, 0x0080FF80); // Light Green
                    string msgText = $"{_statusText}\nGuest instructions: {_stepCount:N0}\nGuest PC: 0x{_lastPc:X8}\nFrames presented: {_frameCount}";
                    DrawTextW(hdc, msgText, -1, ref statusRect, 0);
                }

                EndPaint(hWnd, ref ps);
                return nint.Zero;
            }
            case WM_ERASEBKGND:
                return (nint)1; // Avoid flicker
            case WM_DESTROY:
                PostQuitMessage(0);
                return nint.Zero;
            default:
                return DefWindowProcW(hWnd, msg, wParam, lParam);
        }
    }

    public static void Open(string title = "Xbox 360 Runner", int width = 1280, int height = 720)
    {
        _windowTitle = title;
        if (_hwnd != nint.Zero) return;

        _uiThread = new Thread(() =>
        {
            try
            {
                var hInst = GetModuleHandleW(nint.Zero);
                WNDCLASSEXW wc = new()
                {
                    cbSize = (uint)Marshal.SizeOf<WNDCLASSEXW>(),
                    style = 0x0002 | 0x0001,
                    lpfnWndProc = Marshal.GetFunctionPointerForDelegate(_wndProc),
                    cbClsExtra = 0,
                    cbWndExtra = 0,
                    hInstance = hInst,
                    hIcon = nint.Zero,
                    hCursor = LoadCursorW(nint.Zero, (nint)32512),
                    hbrBackground = nint.Zero,
                    lpszMenuName = null,
                    lpszClassName = "ForzaHorizonWindowClass",
                    hIconSm = nint.Zero
                };

                RegisterClassExW(ref wc);

                RECT rc = new() { left = 0, top = 0, right = width, bottom = height };
                AdjustWindowRect(ref rc, WS_OVERLAPPEDWINDOW, false);
                int winW = rc.right - rc.left;
                int winH = rc.bottom - rc.top;

                int screenW = GetSystemMetrics(0); // SM_CXSCREEN
                int screenH = GetSystemMetrics(1); // SM_CYSCREEN
                int posX = Math.Max(0, (screenW - winW) / 2);
                int posY = Math.Max(0, (screenH - winH) / 2);

                _hwnd = CreateWindowExW(
                    0,
                    "ForzaHorizonWindowClass",
                    title,
                    WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                    posX, posY,
                    winW, winH,
                    nint.Zero, nint.Zero, hInst, nint.Zero);

                ShowWindow(_hwnd, SW_SHOW);
                UpdateWindow(_hwnd);
                _readyEvent.Set();

                while (GetMessageW(out MSG msg, nint.Zero, 0, 0) > 0)
                {
                    TranslateMessage(in msg);
                    DispatchMessageW(in msg);
                }
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"[GameWindow] UI Thread error: {ex.Message}");
                _readyEvent.Set();
            }
        });

        _uiThread.SetApartmentState(ApartmentState.STA);
        _uiThread.IsBackground = true;
        _uiThread.Name = "ForzaHorizon_UI";
        _uiThread.Start();
        _readyEvent.Wait(3000);
    }

    private static long _lastTitleUpdateMs = 0;
    private static long _fpsWindowStartMs = 0;
    private static int _fpsWindowFrames = 0;
    private static volatile float _currentFps = 0.0f;

    public static void NotifyStep(ulong steps, uint lastPc)
    {
        _stepCount = steps;
        _lastPc = lastPc;
        if (_hwnd != nint.Zero && _frameCount == 0)
        {
            InvalidateRect(_hwnd, nint.Zero, false);
        }
    }

    private static long _lastPaintMs = 0;

    public static void NotifyFrame(int frameNum)
    {
        _frameCount = frameNum;
        _statusText = $"Game requested frame presentation #{frameNum}";
        long now = Environment.TickCount64;
        if (_fpsWindowStartMs == 0) _fpsWindowStartMs = now;
        Interlocked.Increment(ref _fpsWindowFrames);
        long elapsed = now - _fpsWindowStartMs;
        if (elapsed >= 500)
        {
            int frames = Interlocked.Exchange(ref _fpsWindowFrames, 0);
            _fpsWindowStartMs = now;
            _currentFps = (float)(frames * 1000.0 / Math.Max(1L, elapsed));
        }
        if (_hwnd != nint.Zero && now - _lastPaintMs >= 16)
        {
            _lastPaintMs = now;
            InvalidateRect(_hwnd, nint.Zero, false);
        }
    }

    public static nint Handle => _hwnd;
}
