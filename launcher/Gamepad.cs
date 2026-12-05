using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Threading;

namespace ReLink;

/// The launcher with an XInput pad (an Xbox pad, or any pad Steam Input shows as one): the pad's presses become the keys that
/// already move through the window, so the focus ring, the switches, the sliders and Windows' own message boxes all answer as
/// they do to the keyboard. Only while a window of this app is in front (never while the game is).
///   D-pad / left stick up, down: the previous / next control (Shift+Tab, Tab); in an open list, its entries
///   left, right: the arrows (sliders, choices)
///   A: press (Space; Enter in an open list or a message box; a closed list opens)
///   B: back (an open list or a message box closes, else Home)
///   LB, RB: the side's pages      LT, RT: the options' tabs      Start: the big button (Play)
sealed class Gamepad
{
    readonly MainWindow w;
    readonly Action<int> page, tab;
    readonly Action back, main;
    readonly DispatcherTimer timer;
    ushort held;
    bool ltHeld, rtHeld;
    long repeatAt;
    int repeatKey;

    const ushort Up = 0x0001, Down = 0x0002, Left = 0x0004, Right = 0x0008, Start = 0x0010, LB = 0x0100, RB = 0x0200, A = 0x1000, B = 0x2000;

    public Gamepad(MainWindow window, Action<int> page, Action<int> tab, Action back, Action main)
    {
        w = window;
        this.page = page;
        this.tab = tab;
        this.back = back;
        this.main = main;
        timer = new DispatcherTimer(DispatcherPriority.Input) { Interval = TimeSpan.FromMilliseconds(33) };
        timer.Tick += Tick;
        if (Environment.GetEnvironmentVariable("RELINK_NO_PAD") is not { Length: > 0 } off || off == "0") timer.Start();
    }

    void Tick(object? sender, EventArgs e)
    {
        if (!Ours())
        {
            held = 0;
            return;
        }
        ushort now = 0;
        bool lt = false, rt = false;
        for (var i = 0; i < 4; i++)
        {
            if (XInputGetState(i, out var st) != 0) continue;
            now |= st.buttons;
            // (the left stick as the D-pad, past half way)
            if (st.ly > 16000) now |= Up;
            if (st.ly < -16000) now |= Down;
            if (st.lx < -16000) now |= Left;
            if (st.lx > 16000) now |= Right;
            lt |= st.lt > 128;
            rt |= st.rt > 128;
        }
        var pressed = (ushort)(now & ~held);
        held = now;
        var dialog = !w.IsActive;   // (a message box of ours in front)
        var list = Keyboard.FocusedElement is DependencyObject d && Owning<ComboBox>(d) is { IsDropDownOpen: true };

        // a direction held repeats, as a key does
        var dir = (now & Up) != 0 ? Up : (now & Down) != 0 ? Down : (now & Left) != 0 ? Left : (now & Right) != 0 ? Right : 0;
        var t = Stopwatch.GetTimestamp();
        if ((pressed & dir) != 0)
        {
            repeatKey = dir;
            repeatAt = t + Stopwatch.Frequency * 2 / 5;
            Direction(dir, dialog, list);
        }
        else if (dir != 0 && dir == repeatKey && t >= repeatAt)
        {
            repeatAt = t + Stopwatch.Frequency / 8;
            Direction(dir, dialog, list);
        }
        else if (dir == 0) repeatKey = 0;

        if ((pressed & A) != 0)
        {
            if (!dialog && !list && Keyboard.FocusedElement is DependencyObject f && Owning<ComboBox>(f) is { } combo) combo.IsDropDownOpen = true;
            else Send(dialog || list ? VK_RETURN : VK_SPACE);
        }
        if ((pressed & B) != 0)
        {
            if (dialog || list) Send(VK_ESCAPE);
            else back();
        }
        if (dialog) return;
        if ((pressed & Start) != 0) main();
        if ((pressed & LB) != 0) page(-1);
        if ((pressed & RB) != 0) page(1);
        if (lt && !ltHeld) tab(-1);
        if (rt && !rtHeld) tab(1);
        ltHeld = lt;
        rtHeld = rt;
    }

    static void Direction(int dir, bool dialog, bool list)
    {
        if (dir == Up) { if (list || dialog) Send(VK_UP); else Send(VK_TAB, shift: true); }
        else if (dir == Down) { if (list || dialog) Send(VK_DOWN); else Send(VK_TAB); }
        else if (dir == Left) Send(VK_LEFT);
        else Send(VK_RIGHT);
    }

    static T? Owning<T>(DependencyObject d) where T : DependencyObject
    {
        for (var p = d; p != null; p = p is System.Windows.Media.Visual or System.Windows.Media.Media3D.Visual3D ? System.Windows.Media.VisualTreeHelper.GetParent(p) : LogicalTreeHelper.GetParent(p))
            if (p is T found) return found;
        return null;
    }

    /// A window of this app in front: the launcher, or one of its message boxes
    bool Ours()
    {
        var fg = GetForegroundWindow();
        if (fg == IntPtr.Zero) return false;
        GetWindowThreadProcessId(fg, out var pid);
        return pid == Environment.ProcessId && new WindowInteropHelper(w).Handle != IntPtr.Zero;
    }

    // ---- the keys, as the keyboard sends them ----
    const ushort VK_TAB = 0x09, VK_RETURN = 0x0D, VK_SHIFT = 0x10, VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28;

    static void Send(ushort vk, bool shift = false)
    {
        var keys = new List<INPUT>();
        if (shift) keys.Add(Key(VK_SHIFT, false));
        keys.Add(Key(vk, false));
        keys.Add(Key(vk, true));
        if (shift) keys.Add(Key(VK_SHIFT, true));
        SendInput((uint)keys.Count, keys.ToArray(), Marshal.SizeOf<INPUT>());
    }

    static INPUT Key(ushort vk, bool up) => new()
    {
        type = 1,
        u = new InputUnion { ki = new KEYBDINPUT { wVk = vk, dwFlags = (up ? 2u : 0u) | (vk is >= 0x21 and <= 0x28 ? 1u : 0u) } },   // (KEYUP, EXTENDEDKEY for the arrows)
    };

    [StructLayout(LayoutKind.Sequential)]
    struct XINPUT_STATE { public uint packet; public ushort buttons; public byte lt, rt; public short lx, ly, rx, ry; }

    [StructLayout(LayoutKind.Sequential)]
    struct KEYBDINPUT { public ushort wVk, wScan; public uint dwFlags, time; public IntPtr dwExtraInfo; }

    [StructLayout(LayoutKind.Sequential)]
    struct MOUSEINPUT { public int dx, dy; public uint mouseData, dwFlags, time; public IntPtr dwExtraInfo; }

    [StructLayout(LayoutKind.Explicit)]
    struct InputUnion { [FieldOffset(0)] public MOUSEINPUT mi; [FieldOffset(0)] public KEYBDINPUT ki; }

    [StructLayout(LayoutKind.Sequential)]
    struct INPUT { public uint type; public InputUnion u; }

    [DllImport("xinput1_4.dll", EntryPoint = "XInputGetState")]
    static extern int XInputGetState(int index, out XINPUT_STATE state);

    [DllImport("user32.dll")]
    static extern uint SendInput(uint n, INPUT[] inputs, int size);

    [DllImport("user32.dll")]
    static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll")]
    static extern uint GetWindowThreadProcessId(IntPtr hwnd, out int pid);
}
