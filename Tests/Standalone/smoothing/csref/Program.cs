// Program.cs - C# reference run of the single-object path of NetSyncTransformApplier
// (InitializeForSingle / AddSingleSnapshot / Tick), using the unmodified NetSyncSmoothing.cs types.
// The applier's own code is Transform-bound, so its Transform-free logic is replayed here line by line.
//
// stdin scenario lines:   INIT sendRateHz
//                         B serverBroadcastTime localReceiveTime
//                         S poseTime seq px py pz qx qy qz qw broadcastTime localNow
//                         T deltaTime localNow
// stdout: one line per T once a snapshot was ingested: x y z qx qy qz qw renderDelay
// Commands starting with A (avatar applier incl. moving floor) and MF (MovingFloorManager) are in FloorHarness.cs.
using System;
using System.Globalization;
using Styly.NetSync;
using UnityEngine;

internal static partial class Program
{
    private static NetSyncTimeEstimator _est;
    private static NetSyncSmoothingSettings _settings;
    private static readonly SendIntervalEstimator IntervalEstimator = new SendIntervalEstimator();
    private static readonly RelayAgeEnvelope RelayAge = new RelayAgeEnvelope();
    private static PoseChannel _channel;
    private static double _configuredInterval = 0.1;
    private static ushort _lastRelaySeq;
    private static double _lastRelayPoseTime;
    private static bool _hasRelaySample;
    private static bool _hasAny;

    private static double D(string s) { return double.Parse(s, CultureInfo.InvariantCulture); }
    private static float F(string s) { return float.Parse(s, CultureInfo.InvariantCulture); }
    private static string P(double v) { return v.ToString("R", CultureInfo.InvariantCulture); }

    // NetSyncTransformApplier.SampleRelayAge
    private static void SampleRelayAge(double broadcastTime, double poseTime, ushort poseSeq, double localNow)
    {
        if (broadcastTime <= 0 || poseTime <= 0) return;
        bool isNew;
        if (!_hasRelaySample) isNew = true;
        else if (poseSeq != 0 && _lastRelaySeq != 0) isNew = SequenceUtil.IsNewer(poseSeq, _lastRelaySeq);
        else isNew = poseTime > _lastRelayPoseTime;
        if (!isNew) return;
        _lastRelaySeq = poseSeq;
        _lastRelayPoseTime = poseTime;
        _hasRelaySample = true;
        RelayAge.AddSample(broadcastTime - poseTime, localNow);
    }

    private static int Main()
    {
        string line;
        while ((line = Console.In.ReadLine()) != null)
        {
            var p = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (p.Length == 0) continue;
            switch (p[0])
            {
                case "INIT":
                    _est = new NetSyncTimeEstimator();
                    _settings = new NetSyncSmoothingSettings();
                    _configuredInterval = 1.0 / Math.Max(1e-6, F(p[1]));
                    _channel = new PoseChannel(_settings.Physical);
                    break;
                case "B":
                    _est.OnRoomBroadcast(D(p[1]), D(p[2]));
                    break;
                case "S":
                {
                    double poseTime = D(p[1]);
                    ushort seq = ushort.Parse(p[2], CultureInfo.InvariantCulture);
                    var pos = new Vector3(F(p[3]), F(p[4]), F(p[5]));
                    var rot = new Quaternion(F(p[6]), F(p[7]), F(p[8]), F(p[9]));
                    _hasAny = true;
                    IntervalEstimator.OnPoseTime(poseTime);
                    SampleRelayAge(D(p[10]), poseTime, seq, D(p[11]));
                    _channel.AddSnapshot(poseTime, seq, new PoseSampleData(pos, rot));
                    break;
                }
                case "T":
                {
                    if (!_hasAny) { Console.WriteLine("NA"); break; }
                    float dt = F(p[1]);
                    double localNow = D(p[2]);
                    var serverNow = _est.EstimateServerNow(localNow);
                    var sendInterval = IntervalEstimator.EstimatedIntervalSeconds(_configuredInterval);
                    var bufferMul = _est.ComputeDynamicBufferMultiplier(sendInterval, _settings.BaseBufferMultiplier,
                        _settings.DynamicBuffer, _settings.DynamicTolerance, _settings.MinBufferMultiplier, _settings.MaxBufferMultiplier);
                    var delay = bufferMul * sendInterval + RelayAge.Current(localNow);
                    var renderServerTime = serverNow - (bufferMul * sendInterval) - RelayAge.Current(localNow);
                    var pose = _channel.Tick(renderServerTime, dt);
                    Console.WriteLine(string.Join(" ", P(pose.Position.x), P(pose.Position.y), P(pose.Position.z),
                        P(pose.Rotation.x), P(pose.Rotation.y), P(pose.Rotation.z), P(pose.Rotation.w), P(delay)));
                    break;
                }
                default:
                    FloorCommand(p);
                    break;
            }
        }
        return 0;
    }
}
