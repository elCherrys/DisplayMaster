using System.Collections.ObjectModel;
using System.Diagnostics;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using DisplayMaster.Services;
using Microsoft.UI.Dispatching;
using Microsoft.Win32;

namespace DisplayMaster.ViewModels;

public sealed record Choice<T>(T Value, string Label)
{
    public override string ToString() => Label;
}

/// <summary>
/// Picture settings (kept by the engine in host.ini, applied to running streams), sign-in
/// autostart (HKCU Run) and app info.
/// </summary>
public sealed partial class SettingsViewModel : ObservableObject
{
    private const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    private const string RunValue = "DisplayMaster";

    private readonly HostClient _host;
    private readonly DispatcherQueueTimer _debounce;
    private readonly EngineSwitch _hotkeySwitch, _installSwitch;
    private bool _loaded, _audioLoaded, _applying;

    public IReadOnlyList<Choice<int>> FrameRates { get; } =
    [
        new(120, Loc.F("Fps_UpTo", 120)), new(90, Loc.F("Fps_UpTo", 90)), new(60, Loc.F("Fps_UpTo", 60)), new(30, Loc.S("Fps_30")),
    ];

    public IReadOnlyList<Choice<double>> Scales { get; } =
    [
        new(1.0, Loc.S("Scale_Sharp")), new(0.75, Loc.S("Scale_Balanced")), new(0.5, Loc.S("Scale_Fast")),
    ];

    public IReadOnlyList<Choice<string>> Codecs { get; } =
    [
        new("auto", Loc.S("Codec_Auto")), new("hevc", "HEVC (H.265)"), new("h264", Loc.S("Codec_H264")), new("av1", Loc.S("Codec_Av1")),
    ];

    public IReadOnlyList<Choice<string>> CaptureModes { get; } =
    [
        new("auto", Loc.S("Capture_Auto")),
        new("wgc", Loc.S("Capture_Wgc")),
        new("dda", Loc.S("Capture_Dda")),
    ];

    public IReadOnlyList<Choice<string>> AudioModes { get; } =
    [
        new("virtual", Loc.S("AudioMode_Virtual")),
        new("default", Loc.S("AudioMode_Default")),
        new("off", Loc.S("AudioMode_Off")),
    ];

    public ObservableCollection<Choice<string>> AudioEndpoints { get; } = new();
    private string _endpointSig = "";

    [ObservableProperty] public partial bool AutoBitrate { get; set; } = true;
    /// <summary>Fixed bitrate in Mbit/s when <see cref="AutoBitrate"/> is off.</summary>
    [ObservableProperty] public partial double BitrateMbps { get; set; } = 40;
    [ObservableProperty] public partial Choice<int>? FrameRate { get; set; }
    [ObservableProperty] public partial Choice<double>? Scale { get; set; }
    [ObservableProperty] public partial Choice<string>? Codec { get; set; }
    [ObservableProperty] public partial Choice<string>? CaptureMode { get; set; }
    /// <summary>Engine started with picture flags: they win, the controls are read-only.</summary>
    [ObservableProperty] public partial bool Locked { get; set; }

    [ObservableProperty] public partial Choice<string>? AudioMode { get; set; }
    [ObservableProperty] public partial Choice<string>? AudioEndpoint { get; set; }
    [ObservableProperty] public partial bool AudioAutoSwitch { get; set; }
    [ObservableProperty] public partial bool AudioLocked { get; set; }
    [ObservableProperty] public partial bool VirtualAudioAvailable { get; set; } = true;
    [ObservableProperty] public partial bool ShowMissingVadWarning { get; set; }
    [ObservableProperty] public partial bool ShowBlockedVadWarning { get; set; }
    [ObservableProperty] public partial string AudioStatusText { get; set; } = "";

    /// <summary>The engine's send-window-to-device shortcut (Ctrl+Alt+Win+Right).</summary>
    [ObservableProperty] public partial bool WindowHotkey { get; set; } = true;
    /// <summary>On, but another app registered the same keys first.</summary>
    [ObservableProperty] public partial bool WindowHotkeyTaken { get; set; }

    /// <summary>USB devices get the bundled DisplayMaster app installed on connect (engine setting).</summary>
    [ObservableProperty] public partial bool AdbAutoInstall { get; set; } = true;

    [ObservableProperty] public partial bool StartWithWindows { get; set; }
    /// <summary>Windows notification when a device connects or disconnects.</summary>
    [ObservableProperty] public partial bool NotifyDevices { get; set; } = true;

    public bool CanEdit => !Locked;
    public bool CanEditAudio => !AudioLocked;
    public bool CanSelectAudioEndpoint => !AudioLocked && AudioMode?.Value == "virtual";
    public string BitrateText => $"{BitrateMbps:0} Mbit/s";
    public string VersionText => Loc.F("About_Version", UpdateService.CurrentVersion.ToString(3));

    public SettingsViewModel(HostClient host, DispatcherQueue dispatcher)
    {
        _host = host;
        _hotkeySwitch = new EngineSwitch(host.SetWindowHotkeyAsync);
        _installSwitch = new EngineSwitch(host.SetAdbAutoInstallAsync);
        // The timer first: setting a property below counts as a change and would use it.
        _debounce = dispatcher.CreateTimer();
        _debounce.Interval = TimeSpan.FromMilliseconds(400);
        _debounce.IsRepeating = false;
        _debounce.Tick += async (_, _) => await _host.SetStreamAsync(
            AutoBitrate ? 0 : (int)Math.Round(BitrateMbps * 1000), FrameRate?.Value ?? 120, Scale?.Value ?? 1.0,
            Codec?.Value ?? "auto", CaptureMode?.Value ?? "auto");
        // Defaults until the engine reports its saved values: not changes to send.
        _applying = true;
        FrameRate = FrameRates[0];
        Scale = Scales[0];
        Codec = Codecs[0];
        CaptureMode = CaptureModes[0];
        AudioMode = AudioModes[0];
        var autoChoice = new Choice<string>("", Loc.S("AudioEndpoint_Auto"));
        AudioEndpoints.Add(autoChoice);
        AudioEndpoint = autoChoice;
        StartWithWindows = ReadAutostart();
        NotifyDevices = ReadAppSetting("NotifyDevices", 1) != 0;
        _applying = false;
    }

    /// <summary>Takes the engine's saved values once; afterwards the controls are the source of truth.</summary>
    public void Load(StreamSettings s)
    {
        Locked = s.Locked;
        OnPropertyChanged(nameof(CanEdit));
        if (_loaded && !s.Locked) return;
        _loaded = true;
        _applying = true;
        AutoBitrate = s.BitrateKbps == 0;
        if (s.BitrateKbps > 0) BitrateMbps = Math.Clamp(s.BitrateKbps / 1000.0, 5, 150);
        FrameRate = FrameRates.MinBy(f => Math.Abs(f.Value - s.MaxFps));
        Scale = Scales.MinBy(c => Math.Abs(c.Value - s.Scale));
        Codec = Codecs.FirstOrDefault(c => c.Value == s.Codec) ?? Codecs[0];
        CaptureMode = CaptureModes.FirstOrDefault(c => c.Value == s.Capture) ?? CaptureModes[0];
        _applying = false;
    }

    public void LoadWindowHotkey(bool enabled, bool active)
    {
        if (!_hotkeySwitch.OnStatus()) return;
        _applying = true;
        WindowHotkey = enabled;
        _applying = false;
        WindowHotkeyTaken = enabled && !active;
    }

    public void LoadAdbAutoInstall(bool enabled)
    {
        if (!_installSwitch.OnStatus()) return;
        _applying = true;
        AdbAutoInstall = enabled;
        _applying = false;
    }

    public void LoadAudio(AudioSettings a, string vadState, bool secureBoot)
    {
        VirtualAudioAvailable = a.VirtualAvailable;
        AudioLocked = a.Locked;
        OnPropertyChanged(nameof(CanEditAudio));
        OnPropertyChanged(nameof(CanSelectAudioEndpoint));

        var eps = a.Endpoints ?? [];
        var sig = string.Join("|", eps.Select(e => $"{e.Id}:{e.Name}:{e.Virtual}:{e.Default}"));
        if (sig != _endpointSig)
        {
            _endpointSig = sig;
            _applying = true;
            var curId = AudioEndpoint?.Value ?? a.EndpointId;
            AudioEndpoints.Clear();
            AudioEndpoints.Add(new("", Loc.S("AudioEndpoint_Auto")));
            foreach (var ep in eps)
            {
                var label = ep.Virtual ? $"{ep.Name} ({Loc.S("AudioEndpoint_VirtualTag")})"
                    : ep.Default ? $"{ep.Name} ({Loc.S("AudioEndpoint_DefaultTag")})"
                    : ep.Name;
                AudioEndpoints.Add(new(ep.Id, label));
            }
            AudioEndpoint = AudioEndpoints.FirstOrDefault(c => c.Value == curId) ?? AudioEndpoints[0];
            _applying = false;
        }

        ShowBlockedVadWarning = vadState is "blocked_secure_boot" or "failed";
        var effectiveMode = _audioLoaded ? (AudioMode?.Value ?? a.Mode) : a.Mode;
        var effectiveEp = _audioLoaded ? (AudioEndpoint?.Value ?? a.EndpointId) : a.EndpointId;
        ShowMissingVadWarning = effectiveMode == "virtual" && !a.VirtualAvailable && string.IsNullOrEmpty(effectiveEp);

        AudioStatusText = a.Mode == "off"
            ? Loc.S("AudioStatus_Off")
            : !string.IsNullOrEmpty(a.Endpoint)
                ? Loc.F("AudioStatus_Capturing", a.Endpoint)
                : effectiveMode == "virtual" && !a.VirtualAvailable && string.IsNullOrEmpty(effectiveEp)
                    ? Loc.S("AudioStatus_NoVirtual")
                    : Loc.S("AudioStatus_Idle");

        if (_audioLoaded && !a.Locked) return;
        _audioLoaded = true;
        _applying = true;
        AudioMode = AudioModes.FirstOrDefault(m => m.Value == (a.Mode == "auto" ? "virtual" : a.Mode)) ?? AudioModes[0];
        AudioEndpoint = AudioEndpoints.FirstOrDefault(c => c.Value == a.EndpointId) ?? AudioEndpoints[0];
        AudioAutoSwitch = a.AutoSwitch;
        _applying = false;
        OnPropertyChanged(nameof(CanSelectAudioEndpoint));
    }

    partial void OnAudioModeChanged(Choice<string>? value)
    {
        OnPropertyChanged(nameof(CanSelectAudioEndpoint));
        if (_applying || AudioLocked || value is null) return;
        ShowMissingVadWarning = value.Value == "virtual" && !VirtualAudioAvailable && string.IsNullOrEmpty(AudioEndpoint?.Value);
        _ = SendAudioAsync();
    }

    partial void OnAudioEndpointChanged(Choice<string>? value)
    {
        if (_applying || AudioLocked || value is null) return;
        ShowMissingVadWarning = AudioMode?.Value == "virtual" && !VirtualAudioAvailable && string.IsNullOrEmpty(value.Value);
        _ = SendAudioAsync();
    }

    partial void OnAudioAutoSwitchChanged(bool value)
    {
        if (_applying || AudioLocked) return;
        _ = SendAudioAsync();
    }

    private Task SendAudioAsync() =>
        _host.SetAudioAsync(AudioMode?.Value ?? "virtual", AudioEndpoint?.Value ?? "", AudioAutoSwitch);

    [RelayCommand]
    private async Task UninstallVadAsync()
    {
        await _host.UninstallVadAsync();
        ShowBlockedVadWarning = false;
    }

    [RelayCommand]
    private static void OpenSoundMixer()
    {
        try
        {
            Process.Start(new ProcessStartInfo("ms-settings:apps-volume") { UseShellExecute = true });
        }
        catch (Exception e)
        {
            Debug.WriteLine($"Opening sound mixer failed: {e.Message}");
        }
    }

    partial void OnAdbAutoInstallChanged(bool value)
    {
        if (!_applying) _installSwitch.Set(value);
    }

    partial void OnWindowHotkeyChanged(bool value)
    {
        if (!_applying) _hotkeySwitch.Set(value);
    }

    partial void OnAutoBitrateChanged(bool value) => Changed();
    partial void OnBitrateMbpsChanged(double value)
    {
        OnPropertyChanged(nameof(BitrateText));
        Changed();
    }
    partial void OnFrameRateChanged(Choice<int>? value) => Changed();
    partial void OnScaleChanged(Choice<double>? value) => Changed();
    partial void OnCodecChanged(Choice<string>? value) => Changed();
    partial void OnCaptureModeChanged(Choice<string>? value) => Changed();

    private void Changed()
    {
        if (_applying || Locked) return;
        _debounce.Stop();
        _debounce.Start();
    }

    // ---------------------------------------------------------------- sign-in autostart

    partial void OnStartWithWindowsChanged(bool value)
    {
        if (_applying) return;
        try
        {
            using var key = Registry.CurrentUser.CreateSubKey(RunKey);
            if (value) key.SetValue(RunValue, $"\"{Environment.ProcessPath}\" --tray");
            else key.DeleteValue(RunValue, throwOnMissingValue: false);
        }
        catch (Exception e)
        {
            Debug.WriteLine($"Autostart change failed: {e.Message}");
        }
    }

    partial void OnNotifyDevicesChanged(bool value)
    {
        if (!_applying) WriteAppSetting("NotifyDevices", value ? 1 : 0);
    }

    // App-only preferences (the engine keeps its own in host.ini).
    private const string AppKey = @"Software\DisplayMaster\App";

    internal static int ReadAppSetting(string name, int fallback)
    {
        using var key = Registry.CurrentUser.OpenSubKey(AppKey);
        return key?.GetValue(name) is int v ? v : fallback;
    }

    internal static void WriteAppSetting(string name, int value)
    {
        try
        {
            using var key = Registry.CurrentUser.CreateSubKey(AppKey);
            key.SetValue(name, value, RegistryValueKind.DWord);
        }
        catch (Exception e)
        {
            Debug.WriteLine($"Saving {name} failed: {e.Message}");
        }
    }

    private static bool ReadAutostart()
    {
        using var key = Registry.CurrentUser.OpenSubKey(RunKey);
        return key?.GetValue(RunValue) is string;
    }

    // ---------------------------------------------------------------- about

    [RelayCommand]
    private static void OpenLogFolder()
    {
        var dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "DisplayMaster");
        Directory.CreateDirectory(dir);
        Process.Start(new ProcessStartInfo(dir) { UseShellExecute = true });
    }

    /// <summary>Outcome of the last log export, shown under the About buttons.</summary>
    [ObservableProperty] public partial string ExportResult { get; set; } = "";

    [RelayCommand]
    private async Task ExportLogsAsync()
    {
        try
        {
            var zip = await LogExport.CreateAsync();
            ExportResult = Loc.F("Export_Done", Path.GetFileName(zip));
            Process.Start("explorer.exe", $"/select,\"{zip}\"");
        }
        catch (Exception e)
        {
            ExportResult = Loc.F("Export_Failed", e.Message);
        }
    }

    [RelayCommand]
    private static void OpenProjectPage() =>
        Process.Start(new ProcessStartInfo($"https://github.com/{UpdateService.Repository}") { UseShellExecute = true });
}
