// SPDX-License-Identifier: GPL-2.0-only
using System.Diagnostics;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace NekoDrop.Service;

public sealed partial class Supervisor
{
    /* awdld warns for every frame it does not parse, several a second (issue #1):
       the first is logged, then one count a minute. */
    readonly object _noiseLock = new();
    DateTime _noiseAt = DateTime.MinValue;
    int _noiseCount;

    void OnAwdldLine(string line)
    {
        if (line.Contains("unhandled frame", StringComparison.Ordinal))
        {
            string? summary = null;
            lock (_noiseLock)
            {
                var now = DateTime.UtcNow;
                if (_noiseAt == DateTime.MinValue) { _noiseAt = now; summary = line + " (repeats are counted once a minute)"; }
                else
                {
                    _noiseCount++;
                    if (now - _noiseAt >= TimeSpan.FromMinutes(1))
                    {
                        summary = $"{_noiseCount} more unhandled frames";
                        _noiseCount = 0;
                        _noiseAt = now;
                    }
                }
            }
            if (summary is not null) Say("awdld: " + summary);
            return;
        }
        Say("awdld: " + line);
        // "peers 1 | rx action 21, data 84 (15 joined) | ...": AWDL data from peers. The
        // RTL8852CE and MT7902 radios print no "rx:" line, so without this a channel move
        // (now reported by the RTL8852CE radio too, #32) never waited for a transfer to end.
        // "data" counts mDNS and other multicast too, which a nearby iPhone keeps sending
        // while its AWDL is up: taken as use, on demand never gave the card back (#153,
        // #157). awdld now also prints "unicast rx N", data for us alone; only that counts
        // as use once it shows up.
        var m = AwdldRxData.Match(line);
        var u = AwdldUnicastRx.Match(line);
        bool unicastKnown = u.Success && long.TryParse(u.Groups[1].Value, out var unicast) && SetUnicast(unicast);
        if (m.Success && long.TryParse(m.Groups[1].Value, out var data))
        {
            if (_awdldRxData >= 0 && data > _awdldRxData)
            {
                _lastData = DateTime.UtcNow;
                if (!unicastKnown) _lastUse = DateTime.UtcNow;
            }
            _awdldRxData = data;
        }
    }

    /// <summary>Takes awdld's unicast count, refreshing the last use when it moved.</summary>
    bool SetUnicast(long unicast)
    {
        if (_awdldUnicastRx >= 0 && unicast > _awdldUnicastRx) _lastUse = DateTime.UtcNow;
        _awdldUnicastRx = unicast;
        return true;
    }

    static readonly System.Text.RegularExpressions.Regex AwdldRxData =
        new(@"\| rx action \d+, data (\d+)", System.Text.RegularExpressions.RegexOptions.CultureInvariant);
    long _awdldRxData = -1, _awdldUnicastRx = -1;
    static readonly System.Text.RegularExpressions.Regex AwdldUnicastRx =
        new(@"\| unicast rx (\d+) \|", System.Text.RegularExpressions.RegexOptions.CultureInvariant);

    internal static string NormalizeRadioLine(string line)
    {
        var at = line.IndexOf("radio: ", StringComparison.Ordinal);
        var text = at >= 0 ? line[(at + 7)..] : line;
        if (text.StartsWith("[+", StringComparison.Ordinal) &&
            text.IndexOf("] ", StringComparison.Ordinal) is > 0 and var close)
            text = text[(close + 2)..];
        return text;
    }

    // A failed write of learned settings must not escape the asynchronous
    // process output handler and terminate the service while it owns the card.
    internal static void SaveLearnedRadioSettings(string source, Action save, Action<string> log)
    {
        try { save(); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            log($"could not save settings learned from the radio ({source}, 0x{e.HResult:X8}): {e.Message}");
        }
    }

    // #286: an AX210's firmware stopped reporting TX status the moment an iPhone
    // appeared (195 frames in flight, "done" frozen); nothing was sent again and the
    // phone could not connect until the user moved the radio by hand. A transmit that
    // stays stuck that long gets the radio restarted, at most every two minutes.
    // That card stalls within seconds on 149 every time and never on 6, so a second
    // stall on a 5 GHz channel goes to the start channel and stops following peers to
    // 5 GHz until the service restarts or the user changes the channel setting.
    readonly TxStallDetector _txStall = new();
    DateTime _txStallRestartAt = DateTime.MinValue;
    bool _avoid5GHz;
    static readonly TimeSpan TxStallCooldown = TimeSpan.FromMinutes(2);

    /// <summary>The channel to restart on after a stall, or 0 to leave the radio alone.</summary>
    internal static int TxStallChannel(int channel, int startChannel, int pinChannel, bool again)
    {
        if (channel == 0) channel = startChannel;
        if (!again) return channel;
        return pinChannel == 0 && channel > 14 && startChannel is > 0 and <= 14 ? startChannel : 0;
    }
    // #403, #284: an MT7922 came up normally and transmitted, but heard nothing on any
    // channel until the PC's power was cut. Only said, not acted on: the radio already
    // resets the card on every start, and that did not help.
    readonly RxDeafDetector _rxDeaf = new();
    static readonly System.Text.RegularExpressions.Regex TxStatsLine =
        new(@"^tx: (\d+) submitted, (\d+) done, (\d+) failed", System.Text.RegularExpressions.RegexOptions.CultureInvariant);

    void OnRadioLine(string line, int generation)
    {
        Say("radio: " + line);
        var text = NormalizeRadioLine(line);
        NoteRadioScan(text);
        // Also from a radio that is stopping: its card must not go to the vendor driver unchecked (#338).
        if (OffBus(text))
            lock (_lock)
                if (!_cfg.CardOffBus) { _cfg.CardOffBus = true; _cfg.Save(); }
        if (generation != Volatile.Read(ref _launchGen)) return;
        if (TxStatsLine.Match(text) is { Success: true } tx &&
            long.TryParse(tx.Groups[1].Value, out var submitted) &&
            long.TryParse(tx.Groups[2].Value, out var done) &&
            long.TryParse(tx.Groups[3].Value, out var failed))
        {
            int restartOn = 0;
            lock (_lock)
            {
                var now = DateTime.UtcNow;
                if (_wanted && generation == _launchGen && State == RadioState.On && _txStall.Observe(submitted, done, failed, now))
                {
                    _txStall.Reset();
                    var again = now - _txStallRestartAt < TxStallCooldown;
                    restartOn = TxStallChannel(_channel, _cfg.StartChannel, _cfg.PinChannel, again);
                    if (restartOn != 0) _txStallRestartAt = now;
                    if (again && restartOn != 0)
                    {
                        _avoid5GHz = true;
                        ++_moveGen;
                        _peerChannel = 0;
                        _cfg.PeerChannel = 0;
                        SaveLearnedRadioSettings("transmit stall", _cfg.Save, Say);
                        Say($"radio: transmit stalled again on channel {_channel}; staying on channel {restartOn}");
                    }
                    else if (!again)
                    {
                        Say($"radio: transmit stalled: {submitted - done - failed} frames without a TX status for {TxStallDetector.Limit.TotalSeconds:0} s; restarting the radio");
                    }
                    else Say("radio: transmit stalled again within two minutes of a restart; leaving it");
                }
            }
            if (restartOn != 0) _ = Task.Run(() => Relaunch(restartOn));
        }
        // The validated NIC_CAPA address is available even when the vendor WLAN returned all zeros.
        if (TapMac.Mt7925FirmwareMac(text) is { } factoryMac)
        {
            lock (_lock)
                if (_wanted && generation == _launchGen && _takenCard is { } card &&
                    card.Profile.Module().Traits.ReportsFirmwareMac &&
                    (_cfg.HardwareMac != factoryMac || _cfg.HardwareMacCard != card.InstanceId))
                {
                    _cfg.HardwareMac = factoryMac;
                    _cfg.HardwareMacCard = card.InstanceId;
                    SaveLearnedRadioSettings("hardware-mac", _cfg.Save, Say);
                }
        }
        if (text == "client gone" || text.StartsWith("client connected (", StringComparison.Ordinal))
        {
            lock (_lock)
            {
                if (generation != _launchGen) return;
                _awdlAttached = text != "client gone";
                ++_awdlPipeVersion;
                Monitor.PulseAll(_lock);
            }
        }
        else if (text.StartsWith("ready on channel", StringComparison.Ordinal))
        {
            bool bootScan, bootBackground;
            lock (_lock)
            {
                if (!_wanted || generation != _launchGen) return;
                _txStall.Reset();
                _rxDeaf.Reset();
                // The on-demand idle clock starts when the radio is up, not when it was
                // woken: a slow bring-up (MT7922 waiting for DMA pages, #239) used to use
                // up the whole idle time, so the card went back 2 s after it was ready.
                if (State != RadioState.On) _lastUse = DateTime.UtcNow;
                State = RadioState.On;
                if (_cfg.CardOffBus) { _cfg.CardOffBus = false; _cfg.Save(); }
                Monitor.PulseAll(_lock);
                bootScan = _wantBootScan;
                bootBackground = _pendingConnect is null;
                _wantBootScan = false;
                if (bootScan) _wifiDownSince = DateTime.MinValue;
            }
            Publish();
            if (bootScan) WifiScan(background: bootBackground);
            // Intel AC 3165/3168 combo cards: the Bluetooth function stops
            // advertising once the Wi-Fi firmware is loaded under BT_COEX_WIFI
            // (publisher status "Waiting"), so the PC could not wake iPhones.
            // Restarting the BT USB device after bring-up brings it back.
            if (_profile.Chip == ChipKind.Iwm)
                _ = Task.Run(() => Card.RestartIntelBluetooth(Say));
        }
        else if (text.StartsWith("bring-up failed: ", StringComparison.Ordinal))
        {
            lock (_lock) _detail = text[17..];
        }
        else if (text.StartsWith("firmware/DMA error:", StringComparison.Ordinal))
        {
            // BE200 #53 reports this as soon as it says ready. AX201 #50
            // reached the same fatal path during its first Wi-Fi association.
            lock (_lock)
                if (Chip.Traits.EarlyFirmwareFault &&
                    DateTime.UtcNow - _startedAt <= TimeSpan.FromSeconds(30))
                    _earlyFirmwareError = true;
        }
        else if (text.StartsWith("rx: ", StringComparison.Ordinal))
        {
            // "... N addressed to us": transfers keep a channel move waiting.
            var parts = text.Split(' ');
            var i = Array.IndexOf(parts, "addressed");
            if (i > 0 && long.TryParse(parts[i - 1], out var n))
            {
                if (n > _rxToUs) { _lastData = DateTime.UtcNow; _lastUse = DateTime.UtcNow; }
                _rxToUs = n;
            }
            if (RxDeafDetector.Frames(text, "rx: ") is { } heard)
            {
                bool changed;
                lock (_lock)
                {
                    changed = generation == _launchGen && State == RadioState.On && Chip.Kind == ChipKind.Mt792x &&
                              _rxDeaf.Observe(heard, _channel, DateTime.UtcNow);
                    if (changed)
                        Say(_rxDeaf.Deaf
                            ? "radio: the card is running but has not received a single frame; if there is Wi-Fi nearby it is stuck: " +
                              "shut the PC down, cut its power for a minute, then start it again (#403)"
                            : "radio: the card receives frames again");
                }
                if (changed) Publish();
            }
            // "... N AWDL action frames": the peer still visits our channel (#122).
            var a = Array.IndexOf(parts, "AWDL");
            if (a > 0 && long.TryParse(parts[a - 1].TrimEnd(','), out var awdl))
            {
                if (awdl > _rxAwdl) _lastAwdlHeard = DateTime.UtcNow;
                _rxAwdl = awdl;
            }
        }
        else if (RxDeafDetector.Frames(text, "scan: ") is { } scanned)
        {
            lock (_lock)
                if (generation == _launchGen) _rxDeaf.Scanned(scanned);
        }
        else if (text.Contains("transmitting allowed here", StringComparison.Ordinal))
        {
            // A beacon or AWDL peer unlocked a passive 5 GHz channel (#11):
            // do not bounce back to channel 6 after 30 s.
            lock (_lock) _channelOpen = true;
        }
        else if (text.StartsWith("event: ", StringComparison.Ordinal))
        {
            OnEvent(text[7..].Split(' ', 2), generation);
        }
    }

    void OnEvent(string[] e, int generation)
    {
        var name = e[0];
        var value = e.Length > 1 ? e[1] : "";
        switch (name)
        {
            case "peer-country":
            case "country":
                if (value.Length == 2 && value != _cfg.Country)
                {
                    lock (_lock)
                    {
                        _cfg.Country = value;
                        SaveLearnedRadioSettings(name, _cfg.Save, Say);
                    }
                    Publish();
                }
                break;
            case "peer-sequence":
                if (value.Split(' ', 2) is [_, var seq] && seq.Split(',').Contains("149")) Saw149(name);
                break;
            case "peer-channel":
                if (int.TryParse(value, out var ch) && (ch == 44 || ch == 149))
                {
                    int moveGen;
                    lock (_lock)
                    {
                        if (_cfg.PinChannel != 0 || generation != _launchGen) break;
                        if (ch == 149) Saw149(name);
                        if (_avoid5GHz) break;
                        if (_peerChannel != ch)
                        {
                            _peerChannel = ch;
                            _peerChannelSince = DateTime.UtcNow;
                        }
                        moveGen = ++_moveGen;
                        if (_channel == ch)
                        {
                            _cfg.PeerChannel = ch;
                            SaveLearnedRadioSettings(name, _cfg.Save, Say);
                            break;
                        }
                    }
                    _ = Task.Run(() => MoveWhenIdle(ch, (moveGen, generation)));
                }
                break;
            case "channel":
                // "44 passive": no transmitting until a beacon or AWDL peer is heard, or
                // the firmware unlocks the channel; if it stays passive, go back to 6 (#11).
                if (value.EndsWith("active", StringComparison.Ordinal))
                {
                    lock (_lock) _channelOpen = true;
                }
                else if (value.EndsWith("passive", StringComparison.Ordinal))
                {
                    int passiveCh;
                    lock (_lock)
                    {
                        if (_cfg.PinChannel != 0 || generation != _launchGen) break;
                        passiveCh = _channel;
                    }
                    _ = Task.Run(async () =>
                    {
                        await Task.Delay(TimeSpan.FromSeconds(30));
                        int moveGen;
                        lock (_lock)
                        {
                            if (_cfg.PinChannel != 0 || !PassiveChannelFallback(generation, passiveCh)) return;
                            moveGen = _moveGen;
                        }
                        var backTo = _cfg.StartChannel;
                        Relaunch(backTo, prepareChannelMove: () =>
                        {
                            if (!PassiveChannelFallback(generation, passiveCh)) return null;
                            return StageAutomaticChannelLearning(_cfg, 0, (moveGen, generation), (_moveGen, _launchGen), () =>
                            {
                                _peerChannel = 0;
                                ++_moveGen;
                                Say($"channel {passiveCh} stayed passive: back to {backTo}");
                            });
                        });
                    });
                }
                break;
            case "wifi-unsupported":
            {
                /* The network's security cannot be joined (#97). If it is the one
                 * Windows was on (not one the user picked in nekodrop), give the
                 * card back so the PC stays online, and remember the network. */
                string ssid;
                bool fallback;
                lock (_lock)
                {
                    ssid = _staSsid;
                    _wifiError = "unsupported-network:" + value;
                    fallback = !_userChose && ssid != "" && EffectiveMode() == NetMode.Concurrent;
                    if (fallback)
                    {
                        _cfg.UnsupportedNetworks[ssid] = new UnsupportedNetwork { Reason = value, SeenUtc = DateTime.UtcNow };
                        SaveLearnedRadioSettings(name, _cfg.Save, Say);
                        _fallbackReason = value;
                    }
                }
                Say($"Wi-Fi: \"{ssid}\" cannot be joined beside AirDrop ({value})" +
                    (fallback ? "; giving the card back to Windows, AirDrop runs on demand" : ""));
                if (fallback) _ = Task.Run(() => Stop("unsupported Wi-Fi security", giveBack: true));
                Publish();
                break;
            }
            case "wifi-yield":
                // The radio pauses the station during AirDrop transfers: the
                // gateway cannot answer then, and the probe must not rejoin.
                // A pause lasts at most 20 s, so "on" needs no "off" to expire.
                lock (_lock) _yieldUntil = DateTime.UtcNow + (value == "on" ? YieldGrace * 2 : YieldGrace);
                break;
            case "wifi":
                string? rescan = null;
                lock (_lock)
                {
                    if (generation != _launchGen || !_wanted) break;
                    _runningStationConnected = value == "connected";
                    Monitor.PulseAll(_lock);
                    if (_wifi != value)
                    {
                        _stationVersion++;
                        _stationRecorded = false;
                    }
                    if (value == "connected")
                    {
                        if (_wifi != "connected") _connectedAt = DateTime.UtcNow;
                        _wifiDownSince = DateTime.MaxValue;
                        _wifiError = "";
                        _mtkBackgroundScans = 0;
                    }
                    else
                    {
                        _connectedAt = DateTime.MaxValue;
                        if (_wifi == "connected" || _wifiDownSince == DateTime.MaxValue) _wifiDownSince = DateTime.UtcNow;
                    }
                    _wifi = value;
                    if (value == "failed" && _runningStation is { } failed && ReferenceEquals(failed, _net))
                    {
                        var now = DateTime.UtcNow;
                        var key = (failed.Ssid, failed.Bssid.ToUpperInvariant(), failed.Channel);
                        if (failed.Bssid != "" && (!_failedAccessPoints.TryGetValue(key, out var until) || until <= now))
                            _failedAccessPoints[key] = now + WifiSelection.FailedApCooldown;
                        // Let the next background scan look at other SSIDs after
                        // an automatic attempt. A manual/Windows choice can still
                        // look for a new BSSID for the same SSID (e.g. hotspot #27).
                        if (_runningJoinOrigin != JoinOrigin.Automatic && !_userOff && !_scanBusy &&
                            _pendingConnect is null && now - _scanAt > StaleScan)
                        {
                            _pendingConnect = (failed.Ssid, null, null, _runningJoinOrigin, true);
                            rescan = failed.Ssid;
                        }
                    }
                }
                Publish();
                if (rescan is { } retry)
                {
                    Say($"Wi-Fi: joining \"{retry}\" failed; scanning for it again");
                    WifiScan(retry);
                }
                break;
            case "bss":
            {
                // "<bssid> <channel> <dBm> <security> <ssid hex>"
                var f = value.Split(' ');
                if (f.Length == 5 && int.TryParse(f[1], out var bch) && int.TryParse(f[2], out var dbm))
                {
                    string ssid;
                    try { ssid = System.Text.Encoding.UTF8.GetString(Convert.FromHexString(f[4])); }
                    catch (FormatException) { break; }
                    lock (_lock)
                        if (generation == _launchGen && _wanted)
                            _scanPending.Add(new(ssid, f[0], bch, dbm, f[3]));
                }
                break;
            }
            case "scan-done":
                lock (_lock)
                {
                    if (generation != _launchGen || !_wanted) break;
                    // Keep all eligible BSSIDs for retries and band selection.
                    // The client's snapshot still shows one row per network name.
                    var on24 = _caps.StationOn24GHz;
                    _scan = _scanPending.Where(ap => WifiSelection.Supports(ap, on24)).ToList();
                    _scanPending = [];
                    _scanBusy = false;
                    _mtkBackgroundScanSsid = null;
                    _scanAt = DateTime.UtcNow;
                    foreach (var key in _failedAccessPoints.Where(p => p.Value <= _scanAt).Select(p => p.Key).ToArray())
                        _failedAccessPoints.Remove(key);
                }
                Publish();
                _ = Task.Run(AfterScan);
                break;
            case "scan-interrupted":
                string? pendingSsid = null;
                lock (_lock)
                {
                    _scanPending = [];
                    _scanBusy = false;
                    _scanAt = DateTime.UtcNow;
                    if (_mtkBackgroundScanSsid is { } hidden) _hiddenProbed.Remove(hidden);
                    _mtkBackgroundScanSsid = null;
                    if (value == "air-drop")
                    {
                        pendingSsid = _pendingConnect?.Ssid;
                    }
                    else if (_pendingConnect is not null)
                    {
                        _pendingConnect = null;
                        _pendingScans = 0;
                        _wifiError = "could not return to the AirDrop channel during the scan";
                    }
                }
                Publish();
                if (pendingSsid is not null) WifiScan(pendingSsid);
                break;
        }
    }
}

/// <summary>
/// Notices a radio whose transmit has stopped: frames in flight ("submitted" minus
/// "done" and "failed" from its "tx:" lines) and no TX status coming back for <see cref="Limit"/>.
/// </summary>
internal sealed class TxStallDetector
{
    public static readonly TimeSpan Limit = TimeSpan.FromSeconds(15);
    /// <summary>Fewer frames than this in flight is ordinary waiting, not a stall.</summary>
    public const long MinInFlight = 32;
    long _completed = -1;
    DateTime _since;

    /// <summary>True when the transmit has been stuck for <see cref="Limit"/>; call <see cref="Reset"/> after acting on it.</summary>
    public bool Observe(long submitted, long done, long failed, DateTime now)
    {
        var completed = done + failed;
        if (completed != _completed || submitted - completed < MinInFlight)
        {
            _completed = completed;
            _since = now;
            return false;
        }
        return now - _since >= Limit;
    }

    public bool Observe(long submitted, long done, DateTime now) => Observe(submitted, done, 0, now);

    public void Reset() => _completed = -1;
}

/// <summary>
/// Notices a card that runs but hears nothing (#403). A quiet 5 GHz channel alone is
/// ordinary, so it also takes a whole scan without a frame, or a 2.4 GHz channel.
/// </summary>
internal sealed class RxDeafDetector
{
    public static readonly TimeSpan Limit = TimeSpan.FromSeconds(60);
    DateTime _since = DateTime.MinValue;
    bool _emptyScan;

    public bool Deaf { get; private set; }

    /// <summary>N in "rx: N frames, ..." or "scan: N frames ...", null for any other line.</summary>
    public static long? Frames(string text, string prefix) =>
        text.StartsWith(prefix, StringComparison.Ordinal) && text[prefix.Length..].Split(' ', 3) is [var n, var unit, ..] &&
        unit.TrimEnd(',') == "frames" && long.TryParse(n, out var frames) ? frames : null;

    public void Scanned(long frames) => _emptyScan = frames == 0;

    /// <summary>`frames` is the radio's total since it started. True when <see cref="Deaf"/> changed.</summary>
    public bool Observe(long frames, int channel, DateTime now)
    {
        var was = Deaf;
        if (frames > 0) { _since = DateTime.MinValue; Deaf = false; }
        else if (_since == DateTime.MinValue) _since = now;
        else if (now - _since >= Limit && (_emptyScan || channel is > 0 and <= 14)) Deaf = true;
        return Deaf != was;
    }

    public void Reset()
    {
        _since = DateTime.MinValue;
        _emptyScan = Deaf = false;
    }
}
