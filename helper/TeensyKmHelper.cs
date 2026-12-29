using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO.Ports;
using System.Management;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

namespace TeensyKmHelper
{
    internal static class NativeWin32
    {
        [StructLayout(LayoutKind.Sequential)]
        public struct POINT { public int X; public int Y; }

        [StructLayout(LayoutKind.Sequential)]
        public struct RECT { public int Left; public int Top; public int Right; public int Bottom; }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Auto)]
        public struct MONITORINFOEX
        {
            public int cbSize;
            public RECT rcMonitor;
            public RECT rcWork;
            public uint dwFlags;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
            public string szDevice;
        }

        public delegate bool MonitorEnumProc(IntPtr hMonitor, IntPtr hdcMonitor, ref RECT lprcMonitor, IntPtr dwData);

        [DllImport("user32.dll")]
        public static extern bool GetCursorPos(out POINT lpPoint);

        [DllImport("user32.dll")]
        public static extern bool SetCursorPos(int x, int y);

        [DllImport("user32.dll")]
        public static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr lprcClip, MonitorEnumProc lpfnEnum, IntPtr dwData);

        [DllImport("user32.dll", CharSet = CharSet.Auto)]
        public static extern bool GetMonitorInfo(IntPtr hMonitor, ref MONITORINFOEX lpmi);

        public static List<Rectangle> GetMonitorRects()
        {
            var list = new List<Rectangle>();
            EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, (IntPtr hMon, IntPtr hdc, ref RECT rc, IntPtr data) =>
            {
                var info = new MONITORINFOEX { cbSize = Marshal.SizeOf(typeof(MONITORINFOEX)) };
                if (GetMonitorInfo(hMon, ref info))
                {
                    list.Add(Rectangle.FromLTRB(
                        info.rcMonitor.Left, info.rcMonitor.Top,
                        info.rcMonitor.Right, info.rcMonitor.Bottom));
                }
                return true;
            }, IntPtr.Zero);
            if (list.Count == 0)
            {
                list.Add(Screen.PrimaryScreen.Bounds);
            }
            return list;
        }
    }

    internal class SharedConfig
    {
        public bool EdgeEnabled = true;
        public char Pc2Side = 'R';       // Where PC2 sits relative to PC1: L, R, U, D
        public int OvershootCounts = 25;
        public int CooldownMs = 250;
        public int Pc2Offset1000 = 0;    // -1000..1000
        public int Pc2Scale1000 = 1000;  // 200..5000 (PC2 size / PC1 size * 1000)
        public int ActivePc = 1;
        public int LocalNodeId = 1;      // 1 = Desktop (PC1), 2 = Laptop (PC2)

        public char LocalExitEdge()
        {
            if (LocalNodeId == 1) return Pc2Side;
            return Opposite(Pc2Side);
        }

        public static char Opposite(char c)
        {
            switch (c)
            {
                case 'L': return 'R';
                case 'R': return 'L';
                case 'U': return 'D';
                case 'D': return 'U';
                default:  return 'N';
            }
        }
    }

    internal class TeensyLinkService : IDisposable
    {
        private readonly object _lock = new object();
        private SerialPort _port;
        private Thread _worker;
        private volatile bool _running = true;
        private volatile bool _monitorsDirty = true;
        private List<Rectangle> _monitors = new List<Rectangle>();

        public readonly SharedConfig Config = new SharedConfig();
        public string ConnectedPortName { get; private set; }
        public bool IsConnected { get; private set; }
        public string StatusText { get; private set; }

        public event Action StateChanged;
        public event Action SyncConfirmed;

        public TeensyLinkService()
        {
            StatusText = "Searching for Teensy 4.1...";
            RefreshMonitors();
            SystemEvents.DisplaySettingsChanged += OnDisplayChanged;
            SystemEvents.PowerModeChanged += OnPowerModeChanged;

            _worker = new Thread(WorkerLoop) { IsBackground = true, Name = "TeensyKmWorker" };
            _worker.Start();
        }

        public List<Rectangle> GetMonitorsSnapshot()
        {
            lock (_lock) { return new List<Rectangle>(_monitors); }
        }

        private void OnDisplayChanged(object sender, EventArgs e) { _monitorsDirty = true; }

        private void OnPowerModeChanged(object sender, PowerModeChangedEventArgs e)
        {
            if (e.Mode == PowerModes.Resume)
            {
                ClosePort();
                _monitorsDirty = true;
            }
        }

        private void RefreshMonitors()
        {
            var rects = NativeWin32.GetMonitorRects();
            lock (_lock) { _monitors = rects; }
            _monitorsDirty = false;
        }

        private static string FindTeensyComPort()
        {
            try
            {
                using (var searcher = new ManagementObjectSearcher(
                    "SELECT DeviceID, Name, PNPDeviceID FROM Win32_PnPEntity WHERE PNPDeviceID LIKE '%VID_16C0&PID_0487%'"))
                {
                    foreach (ManagementObject obj in searcher.Get())
                    {
                        var name = obj["Name"] as string;
                        if (string.IsNullOrEmpty(name)) continue;
                        int open = name.LastIndexOf("(COM", StringComparison.OrdinalIgnoreCase);
                        int close = name.LastIndexOf(')');
                        if (open >= 0 && close > open)
                        {
                            return name.Substring(open + 1, close - open - 1);
                        }
                    }
                }
            }
            catch { }
            return null;
        }

        private void ClosePort()
        {
            lock (_lock)
            {
                if (_port != null)
                {
                    try { _port.Close(); } catch { }
                    try { _port.Dispose(); } catch { }
                    _port = null;
                }
                IsConnected = false;
                ConnectedPortName = null;
            }
        }

        public void SendSwitchToggle()
        {
            SendRawLine("s");
        }

        public void SendSyncNow()
        {
            SendRawLine("C:SYNC\n");
        }

        public void SendConfigUpdate(SharedConfig cfg)
        {
            string line = string.Format("C:SET:{0}:{1}:{2}:{3}:{4}:{5}\n",
                cfg.EdgeEnabled ? 1 : 0, cfg.Pc2Side, cfg.OvershootCounts,
                cfg.CooldownMs, cfg.Pc2Offset1000, cfg.Pc2Scale1000);
            SendRawLine(line);
        }

        private void SendRawLine(string text)
        {
            lock (_lock)
            {
                if (_port == null || !_port.IsOpen) return;
                try
                {
                    byte[] bytes = Encoding.ASCII.GetBytes(text);
                    _port.BaseStream.Write(bytes, 0, bytes.Length);
                }
                catch
                {
                    ClosePort();
                }
            }
        }

        private void HandleIncomingLine(string line)
        {
            if (string.IsNullOrWhiteSpace(line)) return;
            if (line.StartsWith("CFG:"))
            {
                // CFG:<enabled>:<pc2_side>:<overshoot>:<cooldown>:<offset>:<scale>:<active_pc>:<node_id>
                var parts = line.Substring(4).Split(':');
                if (parts.Length >= 8)
                {
                    lock (_lock)
                    {
                        Config.EdgeEnabled = parts[0] == "1";
                        Config.Pc2Side = parts[1].Length > 0 ? parts[1][0] : 'R';
                        int.TryParse(parts[2], out Config.OvershootCounts);
                        int.TryParse(parts[3], out Config.CooldownMs);
                        int.TryParse(parts[4], out Config.Pc2Offset1000);
                        int.TryParse(parts[5], out Config.Pc2Scale1000);
                        int.TryParse(parts[6], out Config.ActivePc);
                        int.TryParse(parts[7], out Config.LocalNodeId);
                        StatusText = string.Format("Connected on {0} (PC{1} - {2})",
                            ConnectedPortName, Config.LocalNodeId,
                            Config.LocalNodeId == 1 ? "Desktop" : "Laptop");
                    }
                    var handler = StateChanged;
                    if (handler != null) handler();
                }
            }
            else if (line == "SYNC_OK")
            {
                var syncHandler = SyncConfirmed;
                if (syncHandler != null) syncHandler();
            }
            else if (line.StartsWith("W:"))
            {
                // W:<entry_edge>:<norm_10000>
                var parts = line.Substring(2).Split(':');
                if (parts.Length >= 2 && parts[0].Length > 0)
                {
                    char entry = parts[0][0];
                    int norm;
                    if (int.TryParse(parts[1], out norm))
                    {
                        WarpCursorToEntryEdge(entry, norm);
                    }
                }
            }
        }

        // Compute outer crossing segment bounds on this PC's virtual desktop
        private void GetEdgeBounds(char edge, out int edgeCoord, out int spanMin, out int spanMax)
        {
            List<Rectangle> mons = GetMonitorsSnapshot();
            int minX = int.MaxValue, maxX = int.MinValue, minY = int.MaxValue, maxY = int.MinValue;
            foreach (var r in mons)
            {
                if (r.Left < minX) minX = r.Left;
                if (r.Right > maxX) maxX = r.Right;
                if (r.Top < minY) minY = r.Top;
                if (r.Bottom > maxY) maxY = r.Bottom;
            }

            if (edge == 'L')
            {
                edgeCoord = minX;
                spanMin = int.MaxValue; spanMax = int.MinValue;
                foreach (var r in mons)
                {
                    if (r.Left <= minX + 4)
                    {
                        if (r.Top < spanMin) spanMin = r.Top;
                        if (r.Bottom > spanMax) spanMax = r.Bottom;
                    }
                }
            }
            else if (edge == 'R')
            {
                edgeCoord = maxX - 1;
                spanMin = int.MaxValue; spanMax = int.MinValue;
                foreach (var r in mons)
                {
                    if (r.Right >= maxX - 4)
                    {
                        if (r.Top < spanMin) spanMin = r.Top;
                        if (r.Bottom > spanMax) spanMax = r.Bottom;
                    }
                }
            }
            else if (edge == 'U')
            {
                edgeCoord = minY;
                spanMin = int.MaxValue; spanMax = int.MinValue;
                foreach (var r in mons)
                {
                    if (r.Top <= minY + 4)
                    {
                        if (r.Left < spanMin) spanMin = r.Left;
                        if (r.Right > spanMax) spanMax = r.Right;
                    }
                }
            }
            else // 'D'
            {
                edgeCoord = maxY - 1;
                spanMin = int.MaxValue; spanMax = int.MinValue;
                foreach (var r in mons)
                {
                    if (r.Bottom >= maxY - 4)
                    {
                        if (r.Left < spanMin) spanMin = r.Left;
                        if (r.Right > spanMax) spanMax = r.Right;
                    }
                }
            }

            if (spanMin >= spanMax) { spanMin = 0; spanMax = 1080; }
        }

        private void WarpCursorToEntryEdge(char entryEdge, int norm10000)
        {
            if (norm10000 < 0) norm10000 = 0;
            if (norm10000 > 10000) norm10000 = 10000;

            int edgeCoord, spanMin, spanMax;
            GetEdgeBounds(entryEdge, out edgeCoord, out spanMin, out spanMax);
            int along = spanMin + (int)Math.Round((spanMax - spanMin - 1) * (norm10000 / 10000.0));
            const int inset = 6;

            int x = along, y = along;
            switch (entryEdge)
            {
                case 'L': x = edgeCoord + inset; y = along; break;
                case 'R': x = edgeCoord - inset; y = along; break;
                case 'U': x = along; y = edgeCoord + inset; break;
                case 'D': x = along; y = edgeCoord - inset; break;
                default: return;
            }
            NativeWin32.SetCursorPos(x, y);
        }

        private void WorkerLoop()
        {
            var rxAccum = new StringBuilder(256);
            long lastInteriorSendTick = 0;

            while (_running)
            {
                if (_monitorsDirty) RefreshMonitors();

                if (!IsConnected)
                {
                    string com = FindTeensyComPort();
                    if (!string.IsNullOrEmpty(com))
                    {
                        try
                        {
                            var sp = new SerialPort(com, 115200)
                            {
                                ReadTimeout = 50,
                                WriteTimeout = 200,
                                DtrEnable = true,
                                RtsEnable = true
                            };
                            sp.Open();
                            lock (_lock)
                            {
                                _port = sp;
                                ConnectedPortName = com;
                                IsConnected = true;
                                StatusText = "Connected on " + com;
                            }
                            SendRawLine("C:GET\n");
                            var handler = StateChanged;
                            if (handler != null) handler();
                        }
                        catch
                        {
                            ClosePort();
                            Thread.Sleep(800);
                            continue;
                        }
                    }
                    else
                    {
                        StatusText = "Waiting for Teensy 4.1 USB Serial...";
                        Thread.Sleep(1000);
                        continue;
                    }
                }

                // 1. Drain any incoming serial lines from Teensy (CFG / W)
                try
                {
                    string chunk = null;
                    lock (_lock)
                    {
                        if (_port != null && _port.IsOpen && _port.BytesToRead > 0)
                        {
                            chunk = _port.ReadExisting();
                        }
                    }
                    if (!string.IsNullOrEmpty(chunk))
                    {
                        foreach (char c in chunk)
                        {
                            if (c == '\r') continue;
                            if (c == '\n')
                            {
                                HandleIncomingLine(rxAccum.ToString());
                                rxAccum.Clear();
                            }
                            else if (rxAccum.Length < 240)
                            {
                                rxAccum.Append(c);
                            }
                            else
                            {
                                rxAccum.Clear();
                            }
                        }
                    }
                }
                catch
                {
                    ClosePort();
                    continue;
                }

                // 2. Poll real OS cursor position (in true physical pixels under PerMonitorV2)
                NativeWin32.POINT pt;
                bool nearBorder = false;
                if (NativeWin32.GetCursorPos(out pt))
                {
                    char exitEdge;
                    lock (_lock) { exitEdge = Config.LocalExitEdge(); }

                    int edgeCoord, spanMin, spanMax;
                    GetEdgeBounds(exitEdge, out edgeCoord, out spanMin, out spanMax);

                    int dist = int.MaxValue;
                    int along = 0;
                    switch (exitEdge)
                    {
                        case 'L': dist = Math.Abs(pt.X - edgeCoord); along = pt.Y; break;
                        case 'R': dist = Math.Abs(edgeCoord - pt.X); along = pt.Y; break;
                        case 'U': dist = Math.Abs(pt.Y - edgeCoord); along = pt.X; break;
                        case 'D': dist = Math.Abs(edgeCoord - pt.Y); along = pt.X; break;
                    }

                    bool inSpan = (along >= spanMin - 2 && along <= spanMax + 2);
                    bool atEdge = inSpan && (dist <= 2);
                    nearBorder = inSpan && (dist <= 120);

                    int norm = 5000;
                    if (spanMax > spanMin)
                    {
                        double ratio = (along - spanMin) / (double)(spanMax - spanMin - 1);
                        if (ratio < 0.0) ratio = 0.0;
                        if (ratio > 1.0) ratio = 1.0;
                        norm = (int)Math.Round(ratio * 10000.0);
                    }

                    long nowTick = Environment.TickCount;
                    if (nearBorder || (nowTick - lastInteriorSendTick) >= 35)
                    {
                        lastInteriorSendTick = nowTick;
                        string msg = string.Format("E:{0}:{1}:{2}\n",
                            atEdge ? exitEdge : 'N', norm, atEdge ? 1 : 0);
                        SendRawLine(msg);
                    }
                }
                // Adaptive cadence: 250 Hz near border, ~30 Hz when interior
                Thread.Sleep(nearBorder ? 4 : 30);
            }
        }

        public void Dispose()
        {
            _running = false;
            SystemEvents.DisplaySettingsChanged -= OnDisplayChanged;
            SystemEvents.PowerModeChanged -= OnPowerModeChanged;
            ClosePort();
        }
    }

    internal class LayoutEditorForm : Form
    {
        private readonly TeensyLinkService _svc;
        private readonly SharedConfig _draft = new SharedConfig();
        private readonly Panel _canvas;
        private readonly CheckBox _chkEnabled;
        private readonly TrackBar _trkOvershoot;
        private readonly TrackBar _trkScale;
        private readonly TrackBar _trkCooldown;
        private readonly Label _lblOvershoot;
        private readonly Label _lblScale;
        private readonly Label _lblCooldown;
        private readonly Label _lblHint;
        private readonly Label _lblSyncStatus;
        private readonly Action _onRemoteConfig;
        private readonly Action _onSyncConfirmed;

        private RectangleF _pc1Rect;
        private RectangleF _pc2Rect;
        private bool _draggingPc2 = false;
        private PointF _dragOffset;

        public LayoutEditorForm(TeensyLinkService svc, Icon appIcon)
        {
            _svc = svc;
            CopyFrom(_svc.Config, _draft);

            SuspendLayout();
            AutoScaleDimensions = new SizeF(96F, 96F);
            AutoScaleMode = AutoScaleMode.Dpi;
            Icon = appIcon;
            Text = "Teensy KM Switch — Monitor Layout & Edge Settings";
            ClientSize = new Size(680, 560);
            MinimumSize = new Size(460, 420);
            FormBorderStyle = FormBorderStyle.Sizable;
            StartPosition = FormStartPosition.CenterScreen;
            AutoScroll = true;
            Padding = new Padding(12);

            var root = new TableLayoutPanel
            {
                Dock = DockStyle.Fill,
                ColumnCount = 2,
                RowCount = 7
            };
            root.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 44F));
            root.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 56F));
            root.RowStyles.Add(new RowStyle(SizeType.Percent, 100F));  // 0: Canvas
            root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // 1: Hint
            root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // 2: Enabled checkbox
            root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // 3: Scale slider
            root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // 4: Overshoot slider
            root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // 5: Cooldown slider
            root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // 6: Buttons

            _canvas = new Panel
            {
                Dock = DockStyle.Fill,
                MinimumSize = new Size(200, 140),
                Margin = new Padding(0, 0, 0, 6),
                BackColor = Color.FromArgb(24, 27, 34),
                BorderStyle = BorderStyle.FixedSingle
            };
            _canvas.GetType().GetProperty("DoubleBuffered",
                System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic)
                .SetValue(_canvas, true, null);
            _canvas.Paint += OnCanvasPaint;
            _canvas.Resize += (s, e) => _canvas.Invalidate();
            _canvas.MouseDown += OnCanvasMouseDown;
            _canvas.MouseMove += OnCanvasMouseMove;
            _canvas.MouseUp += OnCanvasMouseUp;
            root.Controls.Add(_canvas, 0, 0);
            root.SetColumnSpan(_canvas, 2);

            _lblHint = new Label
            {
                Dock = DockStyle.Fill,
                AutoSize = true,
                Margin = new Padding(0, 0, 0, 6),
                Text = "Drag PC2 (Laptop, green) around PC1 (Desktop, blue) to set side & stagger offset."
            };
            root.Controls.Add(_lblHint, 0, 1);
            root.SetColumnSpan(_lblHint, 2);

            _chkEnabled = new CheckBox
            {
                AutoSize = true,
                Margin = new Padding(0, 0, 0, 6),
                Text = "Enable Automatic Monitor-Edge Switching",
                Checked = _draft.EdgeEnabled
            };
            root.Controls.Add(_chkEnabled, 0, 2);
            root.SetColumnSpan(_chkEnabled, 2);

            _lblScale = new Label { AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(0, 8, 8, 0) };
            _trkScale = new TrackBar { Dock = DockStyle.Top, AutoSize = true, TickStyle = TickStyle.BottomRight, Minimum = 350, Maximum = 1600, TickFrequency = 150, Value = Math.Max(350, Math.Min(1600, _draft.Pc2Scale1000)) };
            _trkScale.Scroll += (s, e) => { _draft.Pc2Scale1000 = _trkScale.Value; UpdateLabels(); _canvas.Invalidate(); };
            root.Controls.Add(_lblScale, 0, 3);
            root.Controls.Add(_trkScale, 1, 3);

            _lblOvershoot = new Label { AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(0, 8, 8, 0) };
            _trkOvershoot = new TrackBar { Dock = DockStyle.Top, AutoSize = true, TickStyle = TickStyle.BottomRight, Minimum = 0, Maximum = 150, TickFrequency = 15, Value = Math.Max(0, Math.Min(150, _draft.OvershootCounts)) };
            _trkOvershoot.Scroll += (s, e) => { _draft.OvershootCounts = _trkOvershoot.Value; UpdateLabels(); };
            root.Controls.Add(_lblOvershoot, 0, 4);
            root.Controls.Add(_trkOvershoot, 1, 4);

            _lblCooldown = new Label { AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(0, 8, 8, 0) };
            _trkCooldown = new TrackBar { Dock = DockStyle.Top, AutoSize = true, TickStyle = TickStyle.BottomRight, Minimum = 50, Maximum = 1000, TickFrequency = 100, Value = Math.Max(50, Math.Min(1000, _draft.CooldownMs)) };
            _trkCooldown.Scroll += (s, e) => { _draft.CooldownMs = _trkCooldown.Value; UpdateLabels(); };
            root.Controls.Add(_lblCooldown, 0, 5);
            root.Controls.Add(_trkCooldown, 1, 5);

            var btnBar = new FlowLayoutPanel
            {
                Dock = DockStyle.Fill,
                FlowDirection = FlowDirection.RightToLeft,
                AutoSize = true,
                WrapContents = false,
                Margin = new Padding(0, 8, 0, 0)
            };

            var btnSave = new Button
            {
                Text = "Save && Synchronize All",
                AutoSize = true,
                Padding = new Padding(10, 4, 10, 4),
                Margin = new Padding(8, 0, 0, 0)
            };
            btnSave.Click += (s, e) =>
            {
                _draft.EdgeEnabled = _chkEnabled.Checked;
                _lblSyncStatus.ForeColor = Color.DarkGoldenrod;
                _lblSyncStatus.Text = "Syncing to both Teensys & peer PC...";
                _svc.SendConfigUpdate(_draft);
            };

            var btnClose = new Button
            {
                Text = "Close",
                AutoSize = true,
                Padding = new Padding(10, 4, 10, 4)
            };
            btnClose.Click += (s, e) => Close();

            _lblSyncStatus = new Label
            {
                AutoSize = true,
                Anchor = AnchorStyles.Left,
                Margin = new Padding(0, 6, 8, 0),
                ForeColor = Color.DimGray,
                Text = "Ready (syncs both Teensys + EEPROM + other PC)"
            };

            btnBar.Controls.Add(btnSave);
            btnBar.Controls.Add(btnClose);
            root.Controls.Add(_lblSyncStatus, 0, 6);
            root.Controls.Add(btnBar, 1, 6);

            Controls.Add(root);
            AcceptButton = btnSave;
            CancelButton = btnClose;
            UpdateLabels();
            ResumeLayout(true);

            // Live-update UI if the other PC pushes a sync while this window is open
            _onRemoteConfig = () =>
            {
                try
                {
                    if (IsHandleCreated && !IsDisposed)
                    {
                        BeginInvoke((Action)(() =>
                        {
                            CopyFrom(_svc.Config, _draft);
                            _chkEnabled.Checked = _draft.EdgeEnabled;
                            _trkScale.Value = Math.Max(_trkScale.Minimum, Math.Min(_trkScale.Maximum, _draft.Pc2Scale1000));
                            _trkOvershoot.Value = Math.Max(_trkOvershoot.Minimum, Math.Min(_trkOvershoot.Maximum, _draft.OvershootCounts));
                            _trkCooldown.Value = Math.Max(_trkCooldown.Minimum, Math.Min(_trkCooldown.Maximum, _draft.CooldownMs));
                            UpdateLabels();
                            _canvas.Invalidate();
                        }));
                    }
                }
                catch { }
            };
            _onSyncConfirmed = () =>
            {
                try
                {
                    if (IsHandleCreated && !IsDisposed)
                    {
                        BeginInvoke((Action)(() =>
                        {
                            _lblSyncStatus.ForeColor = Color.ForestGreen;
                            _lblSyncStatus.Text = "Synced to both Teensys & peer PC (" + DateTime.Now.ToString("HH:mm:ss") + ")";
                        }));
                    }
                }
                catch { }
            };
            _svc.StateChanged += _onRemoteConfig;
            _svc.SyncConfirmed += _onSyncConfirmed;
            FormClosed += (s, e) =>
            {
                _svc.StateChanged -= _onRemoteConfig;
                _svc.SyncConfirmed -= _onSyncConfirmed;
            };

            // Clamp initial window size to 85% of current monitor working area on small/high-DPI laptops
            var wa = Screen.FromPoint(Cursor.Position).WorkingArea;
            if (Width > (int)(wa.Width * 0.85)) Width = (int)(wa.Width * 0.85);
            if (Height > (int)(wa.Height * 0.85)) Height = (int)(wa.Height * 0.85);
        }

        private static void CopyFrom(SharedConfig src, SharedConfig dst)
        {
            dst.EdgeEnabled = src.EdgeEnabled;
            dst.Pc2Side = src.Pc2Side;
            dst.OvershootCounts = src.OvershootCounts;
            dst.CooldownMs = src.CooldownMs;
            dst.Pc2Offset1000 = src.Pc2Offset1000;
            dst.Pc2Scale1000 = src.Pc2Scale1000;
            dst.ActivePc = src.ActivePc;
            dst.LocalNodeId = src.LocalNodeId;
        }

        private void UpdateLabels()
        {
            _lblScale.Text = string.Format("PC2 Physical Scale: {0}%", _draft.Pc2Scale1000 / 10);
            _lblOvershoot.Text = string.Format("Edge Overshoot (Hysteresis): {0} counts", _draft.OvershootCounts);
            _lblCooldown.Text = string.Format("Switch Cooldown: {0} ms", _draft.CooldownMs);
        }

        private void ComputeRects()
        {
            float cw = Math.Max(100f, _canvas.ClientSize.Width);
            float ch = Math.Max(100f, _canvas.ClientSize.Height);
            float cx = cw / 2f;
            float cy = ch / 2f;
            float w1 = Math.Min(cw * 0.28f, ch * 0.60f);
            float h1 = w1 * 0.60f;
            _pc1Rect = new RectangleF(cx - w1 / 2f, cy - h1 / 2f, w1, h1);

            float scale = _draft.Pc2Scale1000 / 1000f;
            float w2 = w1 * scale;
            float h2 = h1 * scale;
            float offFrac = _draft.Pc2Offset1000 / 1000f;

            switch (_draft.Pc2Side)
            {
                case 'L':
                    _pc2Rect = new RectangleF(_pc1Rect.Left - w2 - 4f, _pc1Rect.Top + offFrac * h1, w2, h2);
                    break;
                case 'R':
                    _pc2Rect = new RectangleF(_pc1Rect.Right + 4f, _pc1Rect.Top + offFrac * h1, w2, h2);
                    break;
                case 'U':
                    _pc2Rect = new RectangleF(_pc1Rect.Left + offFrac * w1, _pc1Rect.Top - h2 - 4f, w2, h2);
                    break;
                default: // 'D'
                    _pc2Rect = new RectangleF(_pc1Rect.Left + offFrac * w1, _pc1Rect.Bottom + 4f, w2, h2);
                    break;
            }
        }

        private void OnCanvasPaint(object sender, PaintEventArgs e)
        {
            ComputeRects();
            var g = e.Graphics;
            g.SmoothingMode = System.Drawing.Drawing2D.SmoothingMode.AntiAlias;

            using (var b1 = new SolidBrush(Color.FromArgb(46, 108, 196)))
            using (var b2 = new SolidBrush(Color.FromArgb(42, 152, 104)))
            using (var pen = new Pen(Color.White, 2f))
            using (var edgePen = new Pen(Color.Gold, 4f))
            using (var fnt = new Font("Segoe UI", 9.5f, FontStyle.Bold))
            using (var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
            {
                g.FillRectangle(b1, _pc1Rect);
                g.DrawRectangle(pen, _pc1Rect.X, _pc1Rect.Y, _pc1Rect.Width, _pc1Rect.Height);
                g.DrawString("PC1 (Desktop)", fnt, Brushes.White, _pc1Rect, sf);

                g.FillRectangle(b2, _pc2Rect);
                g.DrawRectangle(pen, _pc2Rect.X, _pc2Rect.Y, _pc2Rect.Width, _pc2Rect.Height);
                g.DrawString("PC2 (Laptop)", fnt, Brushes.White, _pc2Rect, sf);

                // Highlight crossing edge in gold
                if (_draft.Pc2Side == 'R')
                    g.DrawLine(edgePen, _pc1Rect.Right, _pc1Rect.Top, _pc1Rect.Right, _pc1Rect.Bottom);
                else if (_draft.Pc2Side == 'L')
                    g.DrawLine(edgePen, _pc1Rect.Left, _pc1Rect.Top, _pc1Rect.Left, _pc1Rect.Bottom);
                else if (_draft.Pc2Side == 'U')
                    g.DrawLine(edgePen, _pc1Rect.Left, _pc1Rect.Top, _pc1Rect.Right, _pc1Rect.Top);
                else
                    g.DrawLine(edgePen, _pc1Rect.Left, _pc1Rect.Bottom, _pc1Rect.Right, _pc1Rect.Bottom);
            }
        }

        private void OnCanvasMouseDown(object sender, MouseEventArgs e)
        {
            ComputeRects();
            if (_pc2Rect.Contains(e.Location))
            {
                _draggingPc2 = true;
                _dragOffset = new PointF(e.X - _pc2Rect.X, e.Y - _pc2Rect.Y);
            }
        }

        private void OnCanvasMouseMove(object sender, MouseEventArgs e)
        {
            if (!_draggingPc2) return;
            float newX = e.X - _dragOffset.X;
            float newY = e.Y - _dragOffset.Y;
            float cx1 = _pc1Rect.X + _pc1Rect.Width / 2f;
            float cy1 = _pc1Rect.Y + _pc1Rect.Height / 2f;
            float cx2 = newX + _pc2Rect.Width / 2f;
            float cy2 = newY + _pc2Rect.Height / 2f;

            float dx = (cx2 - cx1) / _pc1Rect.Width;
            float dy = (cy2 - cy1) / _pc1Rect.Height;

            if (Math.Abs(dx) >= Math.Abs(dy))
            {
                _draft.Pc2Side = (dx >= 0) ? 'R' : 'L';
                int off = (int)Math.Round(((newY - _pc1Rect.Top) / _pc1Rect.Height) * 1000.0);
                _draft.Pc2Offset1000 = Math.Max(-800, Math.Min(800, off));
            }
            else
            {
                _draft.Pc2Side = (dy >= 0) ? 'D' : 'U';
                int off = (int)Math.Round(((newX - _pc1Rect.Left) / _pc1Rect.Width) * 1000.0);
                _draft.Pc2Offset1000 = Math.Max(-800, Math.Min(800, off));
            }
            _canvas.Invalidate();
        }

        private void OnCanvasMouseUp(object sender, MouseEventArgs e) { _draggingPc2 = false; }
    }

    internal class TrayAppContext : ApplicationContext
    {
        private readonly TeensyLinkService _svc;
        private readonly Icon _appIcon;
        private readonly NotifyIcon _tray;
        private readonly ToolStripMenuItem _miStatus;
        private readonly ToolStripMenuItem _miEdgeEnabled;

        [DllImport("user32.dll", CharSet = CharSet.Auto)]
        private static extern bool DestroyIcon(IntPtr handle);

        private static Icon CreateAppIcon()
        {
            using (var bmp = new Bitmap(32, 32))
            using (var g = Graphics.FromImage(bmp))
            {
                g.SmoothingMode = System.Drawing.Drawing2D.SmoothingMode.AntiAlias;
                g.Clear(Color.Transparent);

                // Left monitor (PC1 - Blue)
                using (var b1 = new SolidBrush(Color.FromArgb(46, 108, 196)))
                using (var b2 = new SolidBrush(Color.FromArgb(42, 152, 104)))
                using (var border = new Pen(Color.White, 1.5f))
                using (var arrow = new Pen(Color.Gold, 2.2f))
                {
                    g.FillRectangle(b1, 2, 6, 13, 18);
                    g.DrawRectangle(border, 2, 6, 13, 18);

                    // Right monitor (PC2 - Green)
                    g.FillRectangle(b2, 17, 6, 13, 18);
                    g.DrawRectangle(border, 17, 6, 13, 18);

                    // Gold crossover bridge in center
                    g.DrawLine(arrow, 10, 15, 22, 15);
                    g.DrawLine(arrow, 19, 11, 23, 15);
                    g.DrawLine(arrow, 19, 19, 23, 15);
                }

                IntPtr hIcon = bmp.GetHicon();
                try
                {
                    return (Icon)Icon.FromHandle(hIcon).Clone();
                }
                finally
                {
                    DestroyIcon(hIcon);
                }
            }
        }

        public TrayAppContext()
        {
            _svc = new TeensyLinkService();
            _appIcon = CreateAppIcon();

            _miStatus = new ToolStripMenuItem(_svc.StatusText) { Enabled = false };
            _miEdgeEnabled = new ToolStripMenuItem("Edge Switching Enabled", null, OnToggleEdge)
            {
                Checked = true
            };

            var menu = new ContextMenuStrip();
            menu.Items.Add(_miStatus);
            menu.Items.Add(new ToolStripSeparator());
            menu.Items.Add("Configure Monitor Layout...", null, OnOpenLayout);
            menu.Items.Add("Synchronize Both Teensys & Other PC", null, (s, e) => _svc.SendSyncNow());
            menu.Items.Add(_miEdgeEnabled);
            menu.Items.Add("Switch PC Now", null, (s, e) => _svc.SendSwitchToggle());
            menu.Items.Add(new ToolStripSeparator());
            menu.Items.Add("Exit", null, OnExit);

            _tray = new NotifyIcon
            {
                Icon = _appIcon,
                Text = "Teensy KM Switch Helper",
                ContextMenuStrip = menu,
                Visible = true
            };
            _tray.DoubleClick += OnOpenLayout;

            _svc.StateChanged += () =>
            {
                try
                {
                    if (menu.IsHandleCreated)
                    {
                        menu.BeginInvoke((Action)UpdateMenuState);
                    }
                }
                catch { }
            };
            _svc.SyncConfirmed += () =>
            {
                try
                {
                    _tray.ShowBalloonTip(1500, "Teensy KM Switch", "Settings synchronized to both Teensys & peer PC.", ToolTipIcon.Info);
                }
                catch { }
            };
        }

        private void UpdateMenuState()
        {
            _miStatus.Text = _svc.StatusText;
            _miEdgeEnabled.Checked = _svc.Config.EdgeEnabled;
        }

        private void OnToggleEdge(object sender, EventArgs e)
        {
            _svc.Config.EdgeEnabled = !_svc.Config.EdgeEnabled;
            _svc.SendConfigUpdate(_svc.Config);
            UpdateMenuState();
        }

        private void OnOpenLayout(object sender, EventArgs e)
        {
            using (var dlg = new LayoutEditorForm(_svc, _appIcon))
            {
                dlg.ShowDialog();
            }
        }

        private void OnExit(object sender, EventArgs e)
        {
            _tray.Visible = false;
            _svc.Dispose();
            _appIcon.Dispose();
            Application.Exit();
        }
    }

    internal static class Program
    {
        [STAThread]
        private static void Main()
        {
            bool created;
            using (var mutex = new Mutex(true, "TeensyKmHelper_SingleInstance", out created))
            {
                if (!created) return;
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Application.Run(new TrayAppContext());
            }
        }
    }
}
