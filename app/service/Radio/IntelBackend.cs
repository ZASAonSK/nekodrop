// SPDX-License-Identifier: GPL-2.0-only
namespace NekoDrop.Service;

/// <summary>
/// Intel: one daemon (nekodrop-radio.exe, iwxradio) for every family; the
/// family differences are the card's capabilities and --family.
/// </summary>
public sealed class IntelBackend : IVendorBackend
{
    public RadioVendor Vendor => RadioVendor.Intel;
    public string VendorId => "8086";
    public IReadOnlyList<IChipModule> Chips { get; } = [new IwxChip(), new IwmChip()];

    public IReadOnlyList<string> BuildArgs(IChipModule chip, RadioStart s)
    {
        var args = new List<string> { s.Channel.ToString(), "--width", s.Width.ToString() };
        if (s.Kernel) args.Add("--kernel");
        if (!string.IsNullOrEmpty(s.Country)) args.AddRange(["--country", s.Country]);
        if (s.StaConf is not null) args.AddRange(["--sta-config", s.StaConf]);
        var caps = s.Profile.Capabilities;
        var supported = chip.Supported(s.Profile);
        if (!s.Kernel && caps.SupportsFastSend) args.AddRange(["--tx-window", "64"]);
        if (s.Aggregate && !s.Kernel && caps.SupportsAggregate) args.Add("--aggregate");
        // The firmware scan, the station the plan names and the firmware's Wi-Fi/Bluetooth
        // arbitration are the user-mode radio's; nekodrop-wlan.sys keeps its own.
        if (s.FastUnlock && !s.Kernel && supported.HasFlag(RadioOptions.FastUnlock)) args.Add("--fast-unlock");
        if (s.CoexPlan && !s.Kernel && supported.HasFlag(RadioOptions.CoexPlan)) args.Add("--coex-plan");
        if (s.BtCoexBalanced && !s.Kernel && chip.TakesBtCoex) args.AddRange(["--bt-coex", "1"]);
        if (s.HighThroughput && !s.Kernel && supported.HasFlag(RadioOptions.HighThroughput)) args.Add("--he80");
        if (!s.Kernel) args.AddRange(chip.ChipArgs(s));
        return args;
    }
}

/// <summary>Intel 22000 / AX210 / Bz families (iwxradio).</summary>
public sealed class IwxChip : IChipModule
{
    public ChipKind Kind => ChipKind.Iwx;
    public RadioVendor Vendor => RadioVendor.Intel;
    public string ExeName => "nekodrop-radio.exe";
    // IwxDevice::stop() resets the firmware and DMA; a hard kill leaves the card degraded.
    public ChipTraits Traits { get; } = new() { Stop = RadioStop.QuitCheckExit, EarlyFirmwareFault = true };

    /// <summary>The station options need Concurrent (the radio runs the station); the high-throughput
    /// mode needs A-MPDU sending, which the Bz/MLD cards (BE200, BE201) do not have.</summary>
    public RadioOptions Supported(AdapterProfile profile)
    {
        var caps = profile.Capabilities;
        var options = RadioOptions.None;
        if (caps.SupportsConcurrentWifi)
            options |= RadioOptions.FastUnlock | RadioOptions.CoexPlan | RadioOptions.DataPlaneAccel | RadioOptions.StationWifi6;
        if (caps.SupportsAggregate) options |= RadioOptions.HighThroughput;
        return options;
    }

    /// <summary>AX201 SoF/HR2 (docs/AX201-SOF.md): channel 149 at 20 MHz, without HE80.</summary>
    public RadioStart Adapt(RadioStart s) =>
        s.Ax201SofNarrow149 && s.Profile == CardCatalog.Ax201SofHr && !s.Kernel && s.Channel == 149
            ? s with { Width = 20, HighThroughput = false, AwdlHe80Off = true }
            : s;

    /// <summary>--family when the model was chosen by hand (iwxradio/src/cards.h family_device).</summary>
    public IEnumerable<string> ChipArgs(RadioStart s) =>
        s.Profile.RadioFamily is { Length: > 0 } family ? ["--family", family] : [];
}

/// <summary>
/// Intel 7000-series (AC 3165 / 3168): the integration firmware must be passed
/// explicitly; the daemon loads iwm-7265-17 / iwm-3168-29 from radio/iwm-firmware.
/// Only bare monitor + inject are advertised (no station, aggregation or BT).
/// </summary>
public sealed class IwmChip : IChipModule
{
    public ChipKind Kind => ChipKind.Iwm;
    public RadioVendor Vendor => RadioVendor.Intel;
    public string ExeName => "nekodrop-radio-iwm.exe";
    public ChipTraits Traits { get; } = new() { Stop = RadioStop.QuitCheckExit };
    public bool TakesBtCoex => false;
    public RadioOptions Supported(AdapterProfile profile) => RadioOptions.None;

    /// <summary>--firmware points at the itlwm-format ucode files installed beside the radio.</summary>
    public IEnumerable<string> ChipArgs(RadioStart s)
    {
        var dir = Path.Combine(AppContext.BaseDirectory, "radio", "iwm-firmware");
        return Directory.Exists(dir) ? ["--firmware", dir] : [];
    }
}
