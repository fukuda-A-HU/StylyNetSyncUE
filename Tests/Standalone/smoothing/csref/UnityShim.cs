// UnityShim.cs - the minimum of UnityEngine that NetSyncSmoothing.cs, NetSyncTransformApplier.cs,
// DataStructure.cs and MovingFloorManager.cs use, written for the C# reference harness. Quaternion.Slerp follows Unity's native algorithm (shortest path, nlerp when the
// quaternions are nearly parallel); Quaternion.Angle follows UnityEngine.Quaternion.Angle.
using System;

namespace UnityEngine
{
    public sealed class SerializeFieldAttribute : Attribute { }

    public static class Mathf
    {
        public static float Max(float a, float b) { return a > b ? a : b; }
        public static float Exp(float x) { return MathF.Exp(x); }
        public static float Clamp01(float v) { return v < 0f ? 0f : (v > 1f ? 1f : v); }
        public static float Lerp(float a, float b, float t) { return a + (b - a) * Clamp01(t); }
        public const float Rad2Deg = 57.29578f;
        public static float Atan2(float y, float x) { return (float)Math.Atan2(y, x); }
    }

    public struct Vector3
    {
        public float x, y, z;
        public Vector3(float x, float y, float z) { this.x = x; this.y = y; this.z = z; }
        public static Vector3 zero { get { return new Vector3(0f, 0f, 0f); } }
        public static Vector3 forward { get { return new Vector3(0f, 0f, 1f); } }
        public static Vector3 operator +(Vector3 a, Vector3 b) { return new Vector3(a.x + b.x, a.y + b.y, a.z + b.z); }
        public static Vector3 operator -(Vector3 a, Vector3 b) { return new Vector3(a.x - b.x, a.y - b.y, a.z - b.z); }
        public float sqrMagnitude { get { return x * x + y * y + z * z; } }
        // UnityEngine.Vector3.Normalize: divides by the magnitude above 1e-5, else zero.
        public void Normalize()
        {
            float num = MathF.Sqrt(x * x + y * y + z * z);
            if (num > 1E-05f) { x /= num; y /= num; z /= num; }
            else { x = 0f; y = 0f; z = 0f; }
        }

        public static float Distance(Vector3 a, Vector3 b)
        {
            float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
            return MathF.Sqrt(dx * dx + dy * dy + dz * dz);
        }

        public static Vector3 LerpUnclamped(Vector3 a, Vector3 b, float t)
        {
            return new Vector3(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t);
        }

        public static Vector3 Lerp(Vector3 a, Vector3 b, float t)
        {
            return LerpUnclamped(a, b, Mathf.Clamp01(t));
        }
    }

    public struct Quaternion
    {
        public float x, y, z, w;
        public Quaternion(float x, float y, float z, float w) { this.x = x; this.y = y; this.z = z; this.w = w; }
        public static Quaternion identity { get { return new Quaternion(0, 0, 0, 1); } }

        // Quaternion * Quaternion and Quaternion * Vector3 as in UnityEngine.Quaternion.
        public static Quaternion operator *(Quaternion l, Quaternion r)
        {
            return new Quaternion(
                l.w * r.x + l.x * r.w + l.y * r.z - l.z * r.y,
                l.w * r.y + l.y * r.w + l.z * r.x - l.x * r.z,
                l.w * r.z + l.z * r.w + l.x * r.y - l.y * r.x,
                l.w * r.w - l.x * r.x - l.y * r.y - l.z * r.z);
        }

        public static Vector3 operator *(Quaternion q, Vector3 v)
        {
            float num = q.x * 2f;
            float num2 = q.y * 2f;
            float num3 = q.z * 2f;
            float num4 = q.x * num;
            float num5 = q.y * num2;
            float num6 = q.z * num3;
            float num7 = q.x * num2;
            float num8 = q.x * num3;
            float num9 = q.y * num3;
            float num10 = q.w * num;
            float num11 = q.w * num2;
            float num12 = q.w * num3;
            return new Vector3(
                (1f - (num5 + num6)) * v.x + (num7 - num12) * v.y + (num8 + num11) * v.z,
                (num7 + num12) * v.x + (1f - (num4 + num6)) * v.y + (num9 - num10) * v.z,
                (num8 - num11) * v.x + (num9 + num10) * v.y + (1f - (num4 + num5)) * v.z);
        }

        public static float Dot(Quaternion a, Quaternion b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }

        public static Quaternion Normalize(Quaternion q)
        {
            float mag = MathF.Sqrt(Dot(q, q));
            if (!(mag > 1e-30f) || float.IsInfinity(mag)) return identity;
            return new Quaternion(q.x / mag, q.y / mag, q.z / mag, q.w / mag);
        }

        public static float Angle(Quaternion a, Quaternion b)
        {
            float dot = MathF.Min(MathF.Abs(Dot(a, b)), 1f);
            return dot > 1f - 0.000001f ? 0f : MathF.Acos(dot) * 2f * 57.29578f;
        }

        public static Quaternion SlerpUnclamped(Quaternion a, Quaternion b, float t)
        {
            float dot = Dot(a, b);
            Quaternion tmp = b;
            if (dot < 0f) { dot = -dot; tmp = new Quaternion(-b.x, -b.y, -b.z, -b.w); }
            if (dot < 0.95f)
            {
                float angle = MathF.Acos(dot);
                float sinadiv = 1f / MathF.Sin(angle);
                float sinat = MathF.Sin(angle * t);
                float sinaomt = MathF.Sin(angle * (1f - t));
                return new Quaternion(
                    (a.x * sinaomt + tmp.x * sinat) * sinadiv,
                    (a.y * sinaomt + tmp.y * sinat) * sinadiv,
                    (a.z * sinaomt + tmp.z * sinat) * sinadiv,
                    (a.w * sinaomt + tmp.w * sinat) * sinadiv);
            }
            float inv = 1f - t;
            return Normalize(new Quaternion(a.x * inv + tmp.x * t, a.y * inv + tmp.y * t, a.z * inv + tmp.z * t, a.w * inv + tmp.w * t));
        }

        public static Quaternion Slerp(Quaternion a, Quaternion b, float t)
        {
            return SlerpUnclamped(a, b, Mathf.Clamp01(t));
        }
    }
}

namespace UnityEngine
{
    // Minimal Transform: world pose + lossy scale, no hierarchy. Equality follows UnityEngine.Object:
    // a destroyed object compares equal to null.
    public class Transform
    {
        public Vector3 position = new Vector3(0f, 0f, 0f);
        public Quaternion rotation = Quaternion.identity;
        public Vector3 localPosition = new Vector3(0f, 0f, 0f);
        public Quaternion localRotation = Quaternion.identity;
        public Vector3 lossyScale = new Vector3(1f, 1f, 1f);
        public bool destroyed;

        // TRS: position + rotation * (scale * p)
        public Vector3 TransformPoint(Vector3 p)
        {
            var scaled = new Vector3(p.x * lossyScale.x, p.y * lossyScale.y, p.z * lossyScale.z);
            return position + rotation * scaled;
        }

        private static bool IsNull(Transform t) { return ReferenceEquals(t, null) || t.destroyed; }

        public static bool operator ==(Transform a, Transform b)
        {
            bool an = IsNull(a), bn = IsNull(b);
            if (an || bn) return an && bn;
            return ReferenceEquals(a, b);
        }

        public static bool operator !=(Transform a, Transform b) { return !(a == b); }
        public override bool Equals(object obj) { return obj is Transform t ? this == t : (obj == null && IsNull(this)); }
        public override int GetHashCode() { return System.Runtime.CompilerServices.RuntimeHelpers.GetHashCode(this); }
    }

    public static class Debug
    {
        // The harness prints warnings in the output stream so they can be compared with the C++ port.
        public static void LogWarning(object message) { Console.WriteLine("W " + message); }
    }
}

namespace Styly.NetSync
{
    // Stand-in for the one constant MovingFloorManager takes from NetSyncManager.
    internal static class NetSyncManager
    {
        internal const string PrefixForSystem = "@system:";
    }
}
