// FloorHarness.cs - C# reference run of the moving floor code of the ORIGINAL Unity sources:
//   * NetSyncTransformApplier (avatar mode: AddSnapshot / Tick(..., movingFloor) / ReapplyLatestMovingFloor)
//   * MovingFloorManager (id formatting / parsing, client floor table, boarding, warn-once)
// UnityEngine is the shim in UnityShim.cs (Transform is a plain TRS holder).
//
// Avatar applier commands:
//   AINIT sendRateHz nVirtuals
//   AB serverBroadcastTime localReceiveTime
//   AS poseTime seq flags broadcastTime localNow  physical(7) head(7) right(7) left(7) nVirt virt(7)*nVirt
//   AT deltaTime localNow floor(0|1) [px py pz qx qy qz qw sx sy sz]
//   AR px py pz qx qy qz qw sx sy sz          (ReapplyLatestMovingFloor)
//   (7 = px py pz qx qy qz qw)
//   AT / AR print: applied lastTickApplied  physical(7) head(7) right(7) left(7) virtual(7)*n
// MovingFloorManager commands (see FloorCommand): MFRESET, MFREG, MFMOVE, MFKILL, MFUNREG, MFBOARD, MFLEAVE,
// MFLOCAL, MFSET, MFRM, MFCLR, MFGET, MFFMT, MFENC, MFPARSE, MFYAW.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Reflection;
using System.Text;
using Styly.NetSync;
using UnityEngine;

internal static partial class Program
{
    private static NetSyncTransformApplier _app;
    private static NetSyncTimeEstimator _appEst;
    private static Transform _appPhysical, _appHead, _appRight, _appLeft;
    private static Transform[] _appVirtuals = new Transform[0];
    private static readonly Transform FloorT = new Transform();

    private static MovingFloorManager _mf = new MovingFloorManager();
    private static readonly Dictionary<string, Transform> MfTransforms = new Dictionary<string, Transform>();

    private static TransformData Td7(string[] p, ref int i)
    {
        var td = new TransformData(new Vector3(F(p[i]), F(p[i + 1]), F(p[i + 2])),
            new Quaternion(F(p[i + 3]), F(p[i + 4]), F(p[i + 5]), F(p[i + 6])));
        i += 7;
        return td;
    }

    private static string TPose(Transform t)
    {
        return string.Join(" ", P(t.position.x), P(t.position.y), P(t.position.z),
            P(t.rotation.x), P(t.rotation.y), P(t.rotation.z), P(t.rotation.w));
    }

    private static string SPose(PoseSampleData s)
    {
        return string.Join(" ", P(s.Position.x), P(s.Position.y), P(s.Position.z),
            P(s.Rotation.x), P(s.Rotation.y), P(s.Rotation.z), P(s.Rotation.w));
    }

    private static void ReadFloorPose(string[] p, int i, Transform t)
    {
        t.position = new Vector3(F(p[i]), F(p[i + 1]), F(p[i + 2]));
        t.rotation = new Quaternion(F(p[i + 3]), F(p[i + 4]), F(p[i + 5]), F(p[i + 6]));
        t.lossyScale = new Vector3(F(p[i + 7]), F(p[i + 8]), F(p[i + 9]));
    }

    private static void PrintAvatar(bool applied)
    {
        var sb = new StringBuilder();
        sb.Append(applied ? "1" : "0").Append(' ').Append(_app.LastTickApplied ? "1" : "0");
        sb.Append(' ').Append(SPose(_app.LastPhysicalSample));
        sb.Append(' ').Append(TPose(_appHead));
        sb.Append(' ').Append(TPose(_appRight));
        sb.Append(' ').Append(TPose(_appLeft));
        foreach (var v in _appVirtuals) sb.Append(' ').Append(TPose(v));
        Console.WriteLine(sb.ToString());
    }

    private static string FromHex(string token)
    {
        if (token == "-") return "";
        var bytes = new byte[token.Length / 2];
        for (int k = 0; k < bytes.Length; k++) bytes[k] = Convert.ToByte(token.Substring(2 * k, 2), 16);
        return Encoding.UTF8.GetString(bytes);
    }

    private static void FloorCommand(string[] p)
    {
        switch (p[0])
        {
            case "AINIT":
            {
                _app = new NetSyncTransformApplier();
                _appEst = new NetSyncTimeEstimator();
                int n = int.Parse(p[2], CultureInfo.InvariantCulture);
                _appPhysical = new Transform(); _appHead = new Transform(); _appRight = new Transform(); _appLeft = new Transform();
                _appVirtuals = new Transform[n];
                for (int k = 0; k < n; k++) _appVirtuals[k] = new Transform();
                _app.InitializeForAvatar(_appPhysical, _appHead, _appRight, _appLeft, _appVirtuals, _appEst,
                    new NetSyncSmoothingSettings(), F(p[1]));
                break;
            }
            case "AB":
                _appEst.OnRoomBroadcast(D(p[1]), D(p[2]));
                break;
            case "AS":
            {
                var data = new ClientTransformData();
                data.poseTime = D(p[1]);
                data.poseSeq = ushort.Parse(p[2], CultureInfo.InvariantCulture);
                data.flags = (PoseFlags)byte.Parse(p[3], CultureInfo.InvariantCulture);
                data.relayBroadcastTime = D(p[4]); // 0 in the cross-check: the applier would read the real clock
                int i = 6;
                data.physical = Td7(p, ref i);
                data.head = Td7(p, ref i);
                data.rightHand = Td7(p, ref i);
                data.leftHand = Td7(p, ref i);
                int nv = int.Parse(p[i++], CultureInfo.InvariantCulture);
                data.virtuals = new List<TransformData>();
                for (int k = 0; k < nv; k++) data.virtuals.Add(Td7(p, ref i));
                _app.AddSnapshot(data);
                break;
            }
            case "AT":
            {
                if (!_app.HasAnySnapshot) { Console.WriteLine("NA"); break; }
                bool floor = p[3] == "1";
                if (floor) ReadFloorPose(p, 4, FloorT);
                _app.Tick(F(p[1]), D(p[2]), floor ? FloorT : null);
                PrintAvatar(_app.LastTickApplied);
                break;
            }
            case "AR":
            {
                ReadFloorPose(p, 1, FloorT);
                bool r = _app.ReapplyLatestMovingFloor(FloorT);
                Console.WriteLine("R " + (r ? "1" : "0"));
                PrintAvatar(_app.LastTickApplied);
                break;
            }

            case "MFRESET":
                _mf = new MovingFloorManager();
                MfTransforms.Clear();
                break;
            case "MFREG":
            {
                uint id = uint.Parse(p[1], CultureInfo.InvariantCulture);
                string name = p[2];
                if (!MfTransforms.TryGetValue(name, out var t))
                {
                    t = new Transform();
                    ReadFloorPose(p, 3, t);
                    MfTransforms[name] = t;
                }
                Console.WriteLine("R " + (_mf.RegisterFloor(id, t) ? "1" : "0"));
                break;
            }
            case "MFMOVE":
                if (MfTransforms.TryGetValue(p[1], out var moved)) ReadFloorPose(p, 2, moved);
                break;
            case "MFKILL":
                if (MfTransforms.TryGetValue(p[1], out var killed)) killed.destroyed = true;
                break;
            case "MFUNREG":
                _mf.UnregisterFloor(uint.Parse(p[1], CultureInfo.InvariantCulture));
                break;
            case "MFBOARD":
                Console.WriteLine("B " + (_mf.BoardLocal(uint.Parse(p[1], CultureInfo.InvariantCulture)) ? "1" : "0"));
                break;
            case "MFLEAVE":
                _mf.LeaveLocal();
                break;
            case "MFLOCAL":
            {
                bool ok = _mf.TryGetLocalFloor(out var t);
                Console.WriteLine("L " + _mf.LocalFloorId + " " + (_mf.HasLocalFloor ? "1" : "0") + " " + (ok ? "1 " + TPose(t) : "0"));
                break;
            }
            case "MFSET":
                // MFSET clientNo hex   ("~" = null, "-" = empty string)
                _mf.SetClientFloorId(int.Parse(p[1], CultureInfo.InvariantCulture), p[2] == "~" ? null : FromHex(p[2]));
                break;
            case "MFRM":
                _mf.RemoveClient(int.Parse(p[1], CultureInfo.InvariantCulture));
                break;
            case "MFCLR":
                _mf.ClearClientStates(p[1] == "1");
                break;
            case "MFGET":
            {
                bool ok = _mf.TryGetFloorForClient(int.Parse(p[1], CultureInfo.InvariantCulture), p[2] == "1", out var t);
                Console.WriteLine("G " + (ok ? "1 " + TPose(t) : "0"));
                break;
            }
            case "MFFMT":
                Console.WriteLine("F " + MovingFloorManager.FormatFloorId(uint.Parse(p[1], CultureInfo.InvariantCulture)));
                break;
            case "MFENC":
                Console.WriteLine("E [" + MovingFloorManager.EncodeFloorId(uint.Parse(p[1], CultureInfo.InvariantCulture)) + "]");
                break;
            case "MFPARSE":
            {
                var method = typeof(MovingFloorManager).GetMethod("TryParseFloorId", BindingFlags.NonPublic | BindingFlags.Static);
                var args = new object[] { FromHex(p[1]), 0u };
                bool ok = (bool)method.Invoke(null, args);
                Console.WriteLine("P " + (ok ? "1 " + ((uint)args[1]).ToString(CultureInfo.InvariantCulture) : "0"));
                break;
            }
            case "MFYAW":
                Console.WriteLine("Y " + P(MovingFloorManager.ExtractYawDegrees(new Quaternion(F(p[1]), F(p[2]), F(p[3]), F(p[4])))));
                break;
        }
    }
}
