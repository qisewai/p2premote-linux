param(
    [Parameter(Mandatory)][string]$Address,
    [Parameter(Mandatory)][int]$ListenPort,
    [Parameter(Mandatory)][int]$TurnPort,
    [Parameter(Mandatory)][string]$ProfileFile,
    [ValidateRange(1, 100)][int]$CapacityMbps = 16,
    [int]$Seed = 2718
)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Threading;

public static class LossRelay {
    [System.Runtime.InteropServices.DllImport("winmm.dll")]
    static extern uint timeBeginPeriod(uint ms);

    sealed class Link {
        public UdpClient Upstream;
        public Queue<byte[]> Queue = new Queue<byte[]>();
        public int Queued;
        public double Credit = 24000;
        public long Traffic;
        public long IntervalBytes;
        public double OfferedMbps;
    }

    public static void Run(string ip, int listenPort, int turnPort, string profileFile, int capacityMbps, int seed) {
        timeBeginPeriod(1);
        var address = IPAddress.Parse(ip);
        var turn = new IPEndPoint(address, turnPort);
        using (var listener = new UdpClient(new IPEndPoint(address, listenPort))) {
            var links = new Dictionary<IPEndPoint, Link>();
            var clock = Stopwatch.StartNew();
            var rng = new Random(seed);
            long previous = 0, sampled = 0, reported = 0;
            int packets = 0, injected = 0, overflow = 0;
            string profile = "clean";
            Link viewer = null;
            Console.WriteLine("READY");
            while (true) {
                for (int i = 0; i < 64 && listener.Available > 0; i++) {
                    IPEndPoint peer = null;
                    var bytes = listener.Receive(ref peer);
                    Link link;
                    if (!links.TryGetValue(peer, out link)) {
                        link = new Link { Upstream = new UdpClient(new IPEndPoint(address, 0)) };
                        link.Upstream.Connect(turn);
                        links.Add(peer, link);
                    }
                    link.Upstream.Send(bytes, bytes.Length);
                }
                long now = clock.ElapsedMilliseconds;
                if (now - sampled >= 500) {
                    foreach (var link in links.Values) {
                        link.OfferedMbps = link.IntervalBytes * 0.008 / (now - sampled);
                        link.IntervalBytes = 0;
                    }
                    sampled = now;
                    try {
                        // Keep the old profile format. A suffix lets a running test
                        // step the capacity without rebuilding the relayed session.
                        var requested = File.ReadAllText(profileFile).Trim().Split(':');
                        var mode = requested[0];
                        int nextCapacity = capacityMbps;
                        bool validCapacity = requested.Length == 1 ||
                            (requested.Length == 2 && int.TryParse(requested[1], out nextCapacity) &&
                             nextCapacity >= 1 && nextCapacity <= 100);
                        if (validCapacity && (mode == "rate" || mode == "random" || mode == "clean") &&
                            (mode != profile || nextCapacity != capacityMbps)) {
                            if (viewer == null)
                                foreach (var link in links.Values)
                                    if (viewer == null || link.Traffic > viewer.Traffic) viewer = link;
                            profile = mode;
                            capacityMbps = nextCapacity;
                            Console.WriteLine("PROFILE=" + profile);
                            Console.WriteLine("ms={0} capacity_mbps={1}", now, capacityMbps);
                        }
                    } catch (IOException) {}
                }
                foreach (var pair in links) {
                    var link = pair.Value;
                    link.Credit = Math.Min(24000, link.Credit + (now - previous) * capacityMbps * 125.0);
                    for (int i = 0; i < 128 && link.Upstream.Available > 0; i++) {
                        IPEndPoint source = null;
                        var bytes = link.Upstream.Receive(ref source);
                        bool media = bytes.Length >= 4 && ((bytes[0] & 0xc0) == 0x40 ||
                            (bytes[0] == 0 && bytes[1] == 0x17));
                        if (!media) {
                            listener.Send(bytes, bytes.Length, pair.Key);
                            continue;
                        }
                        link.Traffic += bytes.Length;
                        link.IntervalBytes += bytes.Length;
                        if (link == viewer) {
                            packets++;
                            double loss = profile == "random" ? 0.03 : profile == "rate"
                                ? Math.Min(0.05, Math.Max(0, (link.OfferedMbps / capacityMbps - 0.5) * 0.16)) : 0;
                            if (rng.NextDouble() < loss) { injected++; continue; }
                        }
                        if (link.Queued + bytes.Length > 300000) {
                            if (link == viewer) overflow++;
                            continue;
                        }
                        link.Queued += bytes.Length;
                        link.Queue.Enqueue(bytes);
                    }
                    while (link.Queue.Count > 0 && link.Queue.Peek().Length <= link.Credit) {
                        var bytes = link.Queue.Dequeue();
                        link.Queued -= bytes.Length;
                        link.Credit -= bytes.Length;
                        listener.Send(bytes, bytes.Length, pair.Key);
                    }
                }
                previous = now;
                if (now - reported >= 1000) {
                    Console.WriteLine("ms={0} profile={1} packets={2} injected={3} overflow={4} offered_mbps={5:F2}",
                        now, profile, packets, injected, overflow, viewer == null ? 0 : viewer.OfferedMbps);
                    reported = now;
                    packets = injected = overflow = 0;
                }
                if (listener.Available == 0) Thread.Sleep(1);
            }
        }
    }
}
'@
[LossRelay]::Run($Address, $ListenPort, $TurnPort, $ProfileFile, $CapacityMbps, $Seed)
