// NewLink module for VRCFaceTracking: face and eye tracking from headsets streamed with NewLink (PICO 4 Pro /
// Enterprise, Meta Quest Pro).
//
// While SteamVR streams with face tracking on, NewLink's SteamVR driver sends the headset's face expression weights
// to this PC, in PICO's face packet layout, on one of two local UDP ports (NewLink uses protocol 1):
//   protocol 1 -> 127.0.0.1:29763, 896-byte packets: int64 timestamp, 72 float weights, zero padding;
//   protocol 2 -> 127.0.0.1:29765, the same 896 bytes behind a 16-byte header (byte 2 = 2 for face data).
// NewLink's own fields sit in the packet's reserved area (offset 380 of the 896 bytes; zero in PICO's packets):
//   uint32 magic "NLFE", uint32 source (1 PICO, 2 Meta), uint32 flags (bit 1: eye directions valid), then each eye's
//   direction (left, right; x right, y up, -z ahead). With source 2 the weights are Meta's 70 (XR_FB_face_tracking2).
// This module listens on both, so either protocol works. It does not look for a particular program: it is ready as soon
// as VRCFaceTracking starts, and data flows whenever NewLink streams.
//
// Part of NewLink (GPL-3.0-or-later). Builds against the VRCFaceTracking install (vrcft/build.ps1).
using System;
using System.Collections.Generic;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Threading;
using Microsoft.Extensions.Logging;
using VRCFaceTracking;
using VRCFaceTracking.Core.Library;
using VRCFaceTracking.Core.Params.Data;
using VRCFaceTracking.Core.Params.Expressions;

namespace NewLinkVRCFT
{
    /// <summary>Indexes of PICO's 72 face weights (ARKit-style names, then visemes), in packet order.</summary>
    internal static class P
    {
        public const int EyeLookDown_L = 0, NoseSneer_L = 1, EyeLookIn_L = 2, BrowInnerUp = 3, BrowDown_R = 4, MouthClose = 5,
            MouthLowerDown_R = 6, JawOpen = 7, MouthUpperUp_R = 8, MouthShrugUpper = 9, MouthFunnel = 10, EyeLookIn_R = 11,
            EyeLookDown_R = 12, NoseSneer_R = 13, MouthRollUpper = 14, JawRight = 15, BrowDown_L = 16, MouthShrugLower = 17,
            MouthRollLower = 18, MouthSmile_L = 19, MouthPress_L = 20, MouthSmile_R = 21, MouthPress_R = 22, MouthDimple_R = 23,
            MouthLeft = 24, JawForward = 25, EyeSquint_L = 26, MouthFrown_L = 27, EyeBlink_L = 28, CheekSquint_L = 29,
            BrowOuterUp_L = 30, EyeLookUp_L = 31, JawLeft = 32, MouthStretch_L = 33, MouthPucker = 34, EyeLookUp_R = 35,
            BrowOuterUp_R = 36, CheekSquint_R = 37, EyeBlink_R = 38, MouthUpperUp_L = 39, MouthFrown_R = 40, EyeSquint_R = 41,
            MouthStretch_R = 42, CheekPuff = 43, EyeLookOut_L = 44, EyeLookOut_R = 45, EyeWide_R = 46, EyeWide_L = 47,
            MouthRight = 48, MouthDimple_L = 49, MouthLowerDown_L = 50, TongueOut = 51;
        public const int Count = 72;
    }

    /// <summary>Indexes of Meta's 70 face weights (XrFaceExpression2FB, XR_FB_face_tracking2), in packet order.</summary>
    internal static class M
    {
        public const int BrowLowerer_L = 0, BrowLowerer_R = 1, CheekPuff_L = 2, CheekPuff_R = 3, CheekRaiser_L = 4,
            CheekRaiser_R = 5, CheekSuck_L = 6, CheekSuck_R = 7, ChinRaiser_B = 8, ChinRaiser_T = 9, Dimpler_L = 10,
            Dimpler_R = 11, EyesClosed_L = 12, EyesClosed_R = 13, EyesLookDown_L = 14, EyesLookDown_R = 15,
            EyesLookLeft_L = 16, EyesLookLeft_R = 17, EyesLookRight_L = 18, EyesLookRight_R = 19, EyesLookUp_L = 20,
            EyesLookUp_R = 21, InnerBrowRaiser_L = 22, InnerBrowRaiser_R = 23, JawDrop = 24, JawSidewaysLeft = 25,
            JawSidewaysRight = 26, JawThrust = 27, LidTightener_L = 28, LidTightener_R = 29, LipCornerDepressor_L = 30,
            LipCornerDepressor_R = 31, LipCornerPuller_L = 32, LipCornerPuller_R = 33, LipFunneler_LB = 34,
            LipFunneler_LT = 35, LipFunneler_RB = 36, LipFunneler_RT = 37, LipPressor_L = 38, LipPressor_R = 39,
            LipPucker_L = 40, LipPucker_R = 41, LipStretcher_L = 42, LipStretcher_R = 43, LipSuck_LB = 44, LipSuck_LT = 45,
            LipSuck_RB = 46, LipSuck_RT = 47, LipTightener_L = 48, LipTightener_R = 49, LipsToward = 50,
            LowerLipDepressor_L = 51, LowerLipDepressor_R = 52, MouthLeft = 53, MouthRight = 54, NoseWrinkler_L = 55,
            NoseWrinkler_R = 56, OuterBrowRaiser_L = 57, OuterBrowRaiser_R = 58, UpperLidRaiser_L = 59,
            UpperLidRaiser_R = 60, UpperLipRaiser_L = 61, UpperLipRaiser_R = 62, TongueTipInterdental = 63,
            TongueTipAlveolar = 64, TongueFrontDorsalPalate = 65, TongueMidDorsalPalate = 66, TongueBackDorsalVelar = 67,
            TongueOut = 68, TongueRetreat = 69;
    }

    /// <summary>What a packet carries besides the weights (NewLink's fields in PICO's reserved area).</summary>
    internal struct FaceExtras
    {
        public const int Offset = 380;          // in the 896 bytes after the header
        public const uint Magic = 0x45464C4E;   // "NLFE"
        public const uint SourcePico = 1, SourceMeta = 2;
        public uint Source;                     // SourcePico when the packet has no NewLink fields
        public bool EyeDirValid;
        public float LeftX, LeftY, LeftZ, RightX, RightY, RightZ;
    }

    /// <summary>Reads the face packets NewLink's driver sends; keeps the latest set of weights.</summary>
    internal sealed class FaceReceiver : IDisposable
    {
        public const int PortRaw = 29763;      // protocol 1
        public const int PortHeader = 29765;   // protocol 2
        private const int HeaderSize = 16;
        private const int TimestampSize = 8;

        private readonly object _lock = new object();
        private readonly float[] _weights = new float[P.Count];
        private FaceExtras _extras;
        private readonly List<UdpClient> _sockets = new List<UdpClient>();
        private readonly List<Thread> _threads = new List<Thread>();
        private volatile bool _stop;
        private long _sequence;   // incremented on each packet
        public long Packets => Interlocked.Read(ref _sequence);
        public int LastPort { get; private set; }

        /// <summary>Opens the two ports; returns the ones that could not be opened (in use by another module).</summary>
        public List<string> Start()
        {
            var failed = new List<string>();
            foreach (var port in new[] { PortRaw, PortHeader })
            {
                try
                {
                    var socket = new UdpClient(new IPEndPoint(IPAddress.Loopback, port));
                    socket.Client.ReceiveTimeout = 500;
                    _sockets.Add(socket);
                    var t = new Thread(() => Listen(socket, port)) { IsBackground = true, Name = "NewLink face " + port };
                    _threads.Add(t);
                    t.Start();
                }
                catch (SocketException e)
                {
                    failed.Add(port + " (" + e.SocketErrorCode + ")");
                }
            }
            return failed;
        }

        public bool Listening => _sockets.Count > 0;

        private void Listen(UdpClient socket, int port)
        {
            var from = new IPEndPoint(IPAddress.Any, 0);
            while (!_stop)
            {
                byte[] packet;
                try { packet = socket.Receive(ref from); }
                catch (SocketException) { continue; }        // timeout: check _stop and wait again
                catch (ObjectDisposedException) { return; }
                int offset = WeightsOffset(packet, port);
                if (offset < 0) continue;
                var extras = ReadExtras(packet, offset - TimestampSize);
                lock (_lock)
                {
                    for (int i = 0; i < P.Count; i++)
                    {
                        float v = BitConverter.ToSingle(packet, offset + i * 4);
                        _weights[i] = float.IsFinite(v) ? Math.Clamp(v, 0f, 1f) : 0f;
                    }
                    _extras = extras;
                    LastPort = port;
                }
                Interlocked.Increment(ref _sequence);
            }
        }

        /// <summary>Byte offset of the 72 weights in a packet, or -1 when it is not face data.</summary>
        internal static int WeightsOffset(byte[] packet, int port)
        {
            int start = 0;
            if (port == PortHeader)
            {
                if (packet.Length < HeaderSize || packet[2] != 2) return -1;   // byte 2: tracking type, 2 = face
                start = HeaderSize;
            }
            int offset = start + TimestampSize;
            return packet.Length >= offset + P.Count * 4 ? offset : -1;
        }

        /// <summary>NewLink's fields of a packet whose face data starts at `start` (PICO's packets have none).</summary>
        internal static FaceExtras ReadExtras(byte[] packet, int start)
        {
            var e = new FaceExtras { Source = FaceExtras.SourcePico };
            int at = start + FaceExtras.Offset;
            if (packet.Length < at + 36 || BitConverter.ToUInt32(packet, at) != FaceExtras.Magic) return e;
            e.Source = BitConverter.ToUInt32(packet, at + 4);
            e.EyeDirValid = (BitConverter.ToUInt32(packet, at + 8) & 2) != 0;
            float F(int i) { float v = BitConverter.ToSingle(packet, at + 12 + i * 4); return float.IsFinite(v) ? v : 0f; }
            e.LeftX = F(0); e.LeftY = F(1); e.LeftZ = F(2); e.RightX = F(3); e.RightY = F(4); e.RightZ = F(5);
            return e;
        }

        /// <summary>Copies the latest weights into dest; returns the packet count they belong to.</summary>
        public long Read(float[] dest, out FaceExtras extras)
        {
            lock (_lock)
            {
                Array.Copy(_weights, dest, P.Count);
                extras = _extras;
            }
            return Packets;
        }

        public void Dispose()
        {
            _stop = true;
            foreach (var s in _sockets) s.Close();
            foreach (var t in _threads) t.Join(1000);
            _sockets.Clear();
            _threads.Clear();
        }
    }

    /// <summary>Unified Expressions from PICO's weights.</summary>
    internal static class Mapping
    {
        public static void Eyes(float[] p, UnifiedEyeData eye)
        {
            // Openness: closed by the blink weight; squinting narrows a closing eye a little more.
            eye.Left.Openness = 1f - Math.Clamp(p[P.EyeBlink_L] * (1f + 0.5f * p[P.EyeSquint_L]), 0f, 1f);
            eye.Right.Openness = 1f - Math.Clamp(p[P.EyeBlink_R] * (1f + 0.5f * p[P.EyeSquint_R]), 0f, 1f);
            // Gaze, -1..1 with x to the user's right and y up: for the left eye, looking right is looking in (to the
            // nose); for the right eye it is looking out.
            eye.Left.Gaze.x = p[P.EyeLookIn_L] - p[P.EyeLookOut_L];
            eye.Left.Gaze.y = p[P.EyeLookUp_L] - p[P.EyeLookDown_L];
            eye.Right.Gaze.x = p[P.EyeLookOut_R] - p[P.EyeLookIn_R];
            eye.Right.Gaze.y = p[P.EyeLookUp_R] - p[P.EyeLookDown_R];
        }

        public static void EyeShapes(float[] p, UnifiedExpressionShape[] s)
        {
            Set(s, UnifiedExpressions.EyeSquintLeft, p[P.EyeSquint_L]);
            Set(s, UnifiedExpressions.EyeSquintRight, p[P.EyeSquint_R]);
            Set(s, UnifiedExpressions.EyeWideLeft, p[P.EyeWide_L]);
            Set(s, UnifiedExpressions.EyeWideRight, p[P.EyeWide_R]);
            Set(s, UnifiedExpressions.BrowInnerUpLeft, p[P.BrowInnerUp]);
            Set(s, UnifiedExpressions.BrowInnerUpRight, p[P.BrowInnerUp]);
            Set(s, UnifiedExpressions.BrowOuterUpLeft, p[P.BrowOuterUp_L]);
            Set(s, UnifiedExpressions.BrowOuterUpRight, p[P.BrowOuterUp_R]);
            Set(s, UnifiedExpressions.BrowLowererLeft, p[P.BrowDown_L]);
            Set(s, UnifiedExpressions.BrowLowererRight, p[P.BrowDown_R]);
            Set(s, UnifiedExpressions.BrowPinchLeft, p[P.BrowDown_L]);
            Set(s, UnifiedExpressions.BrowPinchRight, p[P.BrowDown_R]);
        }

        public static void FaceShapes(float[] p, UnifiedExpressionShape[] s)
        {
            Set(s, UnifiedExpressions.JawOpen, p[P.JawOpen]);
            Set(s, UnifiedExpressions.JawLeft, p[P.JawLeft]);
            Set(s, UnifiedExpressions.JawRight, p[P.JawRight]);
            Set(s, UnifiedExpressions.JawForward, p[P.JawForward]);
            Set(s, UnifiedExpressions.MouthClosed, p[P.MouthClose]);

            Set(s, UnifiedExpressions.CheekPuffLeft, p[P.CheekPuff]);
            Set(s, UnifiedExpressions.CheekPuffRight, p[P.CheekPuff]);
            Set(s, UnifiedExpressions.CheekSquintLeft, p[P.CheekSquint_L]);
            Set(s, UnifiedExpressions.CheekSquintRight, p[P.CheekSquint_R]);
            Set(s, UnifiedExpressions.NoseSneerLeft, p[P.NoseSneer_L]);
            Set(s, UnifiedExpressions.NoseSneerRight, p[P.NoseSneer_R]);

            // A sneer also lifts the upper lip: keep only the lift that is not part of it.
            float upperL = Math.Max(0f, p[P.MouthUpperUp_L] - p[P.NoseSneer_L]);
            float upperR = Math.Max(0f, p[P.MouthUpperUp_R] - p[P.NoseSneer_R]);
            Set(s, UnifiedExpressions.MouthUpperUpLeft, upperL);
            Set(s, UnifiedExpressions.MouthUpperUpRight, upperR);
            Set(s, UnifiedExpressions.MouthUpperDeepenLeft, upperL);
            Set(s, UnifiedExpressions.MouthUpperDeepenRight, upperR);
            Set(s, UnifiedExpressions.MouthLowerDownLeft, p[P.MouthLowerDown_L]);
            Set(s, UnifiedExpressions.MouthLowerDownRight, p[P.MouthLowerDown_R]);

            Set(s, UnifiedExpressions.MouthUpperLeft, p[P.MouthLeft]);
            Set(s, UnifiedExpressions.MouthLowerLeft, p[P.MouthLeft]);
            Set(s, UnifiedExpressions.MouthUpperRight, p[P.MouthRight]);
            Set(s, UnifiedExpressions.MouthLowerRight, p[P.MouthRight]);

            Set(s, UnifiedExpressions.MouthCornerPullLeft, p[P.MouthSmile_L]);
            Set(s, UnifiedExpressions.MouthCornerSlantLeft, p[P.MouthSmile_L]);
            Set(s, UnifiedExpressions.MouthCornerPullRight, p[P.MouthSmile_R]);
            Set(s, UnifiedExpressions.MouthCornerSlantRight, p[P.MouthSmile_R]);
            Set(s, UnifiedExpressions.MouthFrownLeft, p[P.MouthFrown_L]);
            Set(s, UnifiedExpressions.MouthFrownRight, p[P.MouthFrown_R]);
            Set(s, UnifiedExpressions.MouthStretchLeft, p[P.MouthStretch_L]);
            Set(s, UnifiedExpressions.MouthStretchRight, p[P.MouthStretch_R]);
            Set(s, UnifiedExpressions.MouthDimpleLeft, p[P.MouthDimple_L]);
            Set(s, UnifiedExpressions.MouthDimpleRight, p[P.MouthDimple_R]);
            Set(s, UnifiedExpressions.MouthPressLeft, p[P.MouthPress_L]);
            Set(s, UnifiedExpressions.MouthPressRight, p[P.MouthPress_R]);
            Set(s, UnifiedExpressions.MouthRaiserUpper, p[P.MouthShrugUpper]);
            Set(s, UnifiedExpressions.MouthRaiserLower, p[P.MouthShrugLower]);

            foreach (var e in new[] { UnifiedExpressions.LipFunnelUpperLeft, UnifiedExpressions.LipFunnelUpperRight,
                                      UnifiedExpressions.LipFunnelLowerLeft, UnifiedExpressions.LipFunnelLowerRight })
                Set(s, e, p[P.MouthFunnel]);
            foreach (var e in new[] { UnifiedExpressions.LipPuckerUpperLeft, UnifiedExpressions.LipPuckerUpperRight,
                                      UnifiedExpressions.LipPuckerLowerLeft, UnifiedExpressions.LipPuckerLowerRight })
                Set(s, e, p[P.MouthPucker]);
            Set(s, UnifiedExpressions.LipSuckUpperLeft, p[P.MouthRollUpper]);
            Set(s, UnifiedExpressions.LipSuckUpperRight, p[P.MouthRollUpper]);
            Set(s, UnifiedExpressions.LipSuckLowerLeft, p[P.MouthRollLower]);
            Set(s, UnifiedExpressions.LipSuckLowerRight, p[P.MouthRollLower]);

            Set(s, UnifiedExpressions.TongueOut, p[P.TongueOut]);
        }

        internal static void Set(UnifiedExpressionShape[] s, UnifiedExpressions e, float v) => s[(int)e].Weight = v;
    }

    /// <summary>Unified Expressions from Meta's weights (Quest Pro), which map almost one to one.</summary>
    internal static class MetaMapping
    {
        private static void Set(UnifiedExpressionShape[] s, UnifiedExpressions e, float v) => Mapping.Set(s, e, v);

        private static float Angle(float component) => (float)Math.Asin(Math.Clamp(component, -1f, 1f));

        public static void Eyes(float[] m, in FaceExtras x, UnifiedEyeData eye)
        {
            // Openness: closed by EyesClosed; a tightened lid closes a closing eye a little more.
            eye.Left.Openness = 1f - Math.Clamp(m[M.EyesClosed_L] + m[M.EyesClosed_L] * m[M.LidTightener_L], 0f, 1f);
            eye.Right.Openness = 1f - Math.Clamp(m[M.EyesClosed_R] + m[M.EyesClosed_R] * m[M.LidTightener_R], 0f, 1f);
            if (x.EyeDirValid)
            {
                // Each eye's own direction from the eye tracker (x to the user's right, y up), as angles in radians
                // like the other Quest Pro modules give VRCFaceTracking.
                eye.Left.Gaze.x = Angle(x.LeftX); eye.Left.Gaze.y = Angle(x.LeftY);
                eye.Right.Gaze.x = Angle(x.RightX); eye.Right.Gaze.y = Angle(x.RightY);
            }
            else
            {
                // From the eye-look weights. Meta names the side the eye turns to (the user's left or right).
                eye.Left.Gaze.x = m[M.EyesLookRight_L] - m[M.EyesLookLeft_L];
                eye.Left.Gaze.y = m[M.EyesLookUp_L] - m[M.EyesLookDown_L];
                eye.Right.Gaze.x = m[M.EyesLookRight_R] - m[M.EyesLookLeft_R];
                eye.Right.Gaze.y = m[M.EyesLookUp_R] - m[M.EyesLookDown_R];
            }
        }

        public static void EyeShapes(float[] m, UnifiedExpressionShape[] s)
        {
            Set(s, UnifiedExpressions.EyeSquintLeft, m[M.LidTightener_L]);
            Set(s, UnifiedExpressions.EyeSquintRight, m[M.LidTightener_R]);
            Set(s, UnifiedExpressions.EyeWideLeft, m[M.UpperLidRaiser_L]);
            Set(s, UnifiedExpressions.EyeWideRight, m[M.UpperLidRaiser_R]);
            Set(s, UnifiedExpressions.BrowInnerUpLeft, m[M.InnerBrowRaiser_L]);
            Set(s, UnifiedExpressions.BrowInnerUpRight, m[M.InnerBrowRaiser_R]);
            Set(s, UnifiedExpressions.BrowOuterUpLeft, m[M.OuterBrowRaiser_L]);
            Set(s, UnifiedExpressions.BrowOuterUpRight, m[M.OuterBrowRaiser_R]);
            Set(s, UnifiedExpressions.BrowLowererLeft, m[M.BrowLowerer_L]);
            Set(s, UnifiedExpressions.BrowLowererRight, m[M.BrowLowerer_R]);
            Set(s, UnifiedExpressions.BrowPinchLeft, m[M.BrowLowerer_L]);
            Set(s, UnifiedExpressions.BrowPinchRight, m[M.BrowLowerer_R]);
        }

        public static void FaceShapes(float[] m, UnifiedExpressionShape[] s)
        {
            Set(s, UnifiedExpressions.JawOpen, m[M.JawDrop]);
            Set(s, UnifiedExpressions.JawLeft, m[M.JawSidewaysLeft]);
            Set(s, UnifiedExpressions.JawRight, m[M.JawSidewaysRight]);
            Set(s, UnifiedExpressions.JawForward, m[M.JawThrust]);
            Set(s, UnifiedExpressions.MouthClosed, m[M.LipsToward]);

            Set(s, UnifiedExpressions.CheekPuffLeft, m[M.CheekPuff_L]);
            Set(s, UnifiedExpressions.CheekPuffRight, m[M.CheekPuff_R]);
            Set(s, UnifiedExpressions.CheekSuckLeft, m[M.CheekSuck_L]);
            Set(s, UnifiedExpressions.CheekSuckRight, m[M.CheekSuck_R]);
            Set(s, UnifiedExpressions.CheekSquintLeft, m[M.CheekRaiser_L]);
            Set(s, UnifiedExpressions.CheekSquintRight, m[M.CheekRaiser_R]);
            Set(s, UnifiedExpressions.NoseSneerLeft, m[M.NoseWrinkler_L]);
            Set(s, UnifiedExpressions.NoseSneerRight, m[M.NoseWrinkler_R]);

            // The nose wrinkle raises the upper lip too: only the rest is the lip's own raise.
            float upL = Math.Max(0f, m[M.UpperLipRaiser_L] - m[M.NoseWrinkler_L]);
            float upR = Math.Max(0f, m[M.UpperLipRaiser_R] - m[M.NoseWrinkler_R]);
            Set(s, UnifiedExpressions.MouthUpperUpLeft, upL);
            Set(s, UnifiedExpressions.MouthUpperUpRight, upR);
            Set(s, UnifiedExpressions.MouthUpperDeepenLeft, upL);
            Set(s, UnifiedExpressions.MouthUpperDeepenRight, upR);
            Set(s, UnifiedExpressions.MouthLowerDownLeft, m[M.LowerLipDepressor_L]);
            Set(s, UnifiedExpressions.MouthLowerDownRight, m[M.LowerLipDepressor_R]);
            Set(s, UnifiedExpressions.MouthUpperLeft, m[M.MouthLeft]);
            Set(s, UnifiedExpressions.MouthLowerLeft, m[M.MouthLeft]);
            Set(s, UnifiedExpressions.MouthUpperRight, m[M.MouthRight]);
            Set(s, UnifiedExpressions.MouthLowerRight, m[M.MouthRight]);

            Set(s, UnifiedExpressions.MouthCornerPullLeft, m[M.LipCornerPuller_L]);
            Set(s, UnifiedExpressions.MouthCornerSlantLeft, m[M.LipCornerPuller_L]);
            Set(s, UnifiedExpressions.MouthCornerPullRight, m[M.LipCornerPuller_R]);
            Set(s, UnifiedExpressions.MouthCornerSlantRight, m[M.LipCornerPuller_R]);
            Set(s, UnifiedExpressions.MouthFrownLeft, m[M.LipCornerDepressor_L]);
            Set(s, UnifiedExpressions.MouthFrownRight, m[M.LipCornerDepressor_R]);
            Set(s, UnifiedExpressions.MouthStretchLeft, m[M.LipStretcher_L]);
            Set(s, UnifiedExpressions.MouthStretchRight, m[M.LipStretcher_R]);
            Set(s, UnifiedExpressions.MouthDimpleLeft, m[M.Dimpler_L]);
            Set(s, UnifiedExpressions.MouthDimpleRight, m[M.Dimpler_R]);
            Set(s, UnifiedExpressions.MouthRaiserUpper, m[M.ChinRaiser_T]);
            Set(s, UnifiedExpressions.MouthRaiserLower, m[M.ChinRaiser_B]);
            Set(s, UnifiedExpressions.MouthPressLeft, m[M.LipPressor_L]);
            Set(s, UnifiedExpressions.MouthPressRight, m[M.LipPressor_R]);
            Set(s, UnifiedExpressions.MouthTightenerLeft, m[M.LipTightener_L]);
            Set(s, UnifiedExpressions.MouthTightenerRight, m[M.LipTightener_R]);

            Set(s, UnifiedExpressions.LipFunnelUpperLeft, m[M.LipFunneler_LT]);
            Set(s, UnifiedExpressions.LipFunnelUpperRight, m[M.LipFunneler_RT]);
            Set(s, UnifiedExpressions.LipFunnelLowerLeft, m[M.LipFunneler_LB]);
            Set(s, UnifiedExpressions.LipFunnelLowerRight, m[M.LipFunneler_RB]);
            Set(s, UnifiedExpressions.LipPuckerUpperLeft, m[M.LipPucker_L]);
            Set(s, UnifiedExpressions.LipPuckerLowerLeft, m[M.LipPucker_L]);
            Set(s, UnifiedExpressions.LipPuckerUpperRight, m[M.LipPucker_R]);
            Set(s, UnifiedExpressions.LipPuckerLowerRight, m[M.LipPucker_R]);
            // A raised upper lip cannot be sucked in: Meta reports both at once on some faces.
            Set(s, UnifiedExpressions.LipSuckUpperLeft, Math.Min(1f - MathF.Pow(m[M.UpperLipRaiser_L], 1f / 6f), m[M.LipSuck_LT]));
            Set(s, UnifiedExpressions.LipSuckUpperRight, Math.Min(1f - MathF.Pow(m[M.UpperLipRaiser_R], 1f / 6f), m[M.LipSuck_RT]));
            Set(s, UnifiedExpressions.LipSuckLowerLeft, m[M.LipSuck_LB]);
            Set(s, UnifiedExpressions.LipSuckLowerRight, m[M.LipSuck_RB]);

            Set(s, UnifiedExpressions.TongueOut, m[M.TongueOut]);
        }
    }

    public class NewLinkTrackingModule : ExtTrackingModule
    {
        private FaceReceiver _receiver;
        private readonly float[] _weights = new float[P.Count];
        private long _lastSequence;
        private bool _eye, _expression, _announced;

        public override (bool SupportsEye, bool SupportsExpression) Supported => (true, true);

        public override (bool eyeSuccess, bool expressionSuccess) Initialize(bool eyeAvailable, bool expressionAvailable)
        {
            ModuleInformation.Name = "NewLink";
            var icon = GetType().Assembly.GetManifestResourceStream("newlink.png");
            if (icon != null) ModuleInformation.StaticImages = new List<Stream> { icon };

            _receiver = new FaceReceiver();
            var failed = _receiver.Start();
            foreach (var f in failed)
                Logger.LogWarning("Port {Port} is in use (another PICO module?): that face tracking protocol will not reach NewLink's module.", f);
            if (!_receiver.Listening)
            {
                Logger.LogError("Could not listen for PICO face data: both ports are in use. Remove or disable the other PICO module.");
                return (false, false);
            }

            _eye = eyeAvailable;
            _expression = expressionAvailable;
            Logger.LogInformation("Listening for face data from NewLink on 127.0.0.1:{Raw} (protocol 1) and :{Header} (protocol 2). " +
                "Data arrives while SteamVR streams with face tracking on in NewLink.", FaceReceiver.PortRaw, FaceReceiver.PortHeader);
            return (eyeAvailable, expressionAvailable);
        }

        public override void Update()
        {
            if (Status != ModuleState.Active || _receiver == null)
            {
                Thread.Sleep(100);
                return;
            }
            long seq = _receiver.Read(_weights, out var extras);
            if (seq == _lastSequence)
            {
                Thread.Sleep(5);   // nothing new yet (the service sends about 90 packets a second while streaming)
                return;
            }
            _lastSequence = seq;
            if (!_announced)
            {
                _announced = true;
                Logger.LogInformation("Receiving {Source} face data on port {Port}.",
                    extras.Source == FaceExtras.SourceMeta ? "Meta" : "PICO", _receiver.LastPort);
            }

            var data = UnifiedTracking.Data;
            if (extras.Source == FaceExtras.SourceMeta)
            {
                if (_eye)
                {
                    MetaMapping.Eyes(_weights, extras, data.Eye);
                    MetaMapping.EyeShapes(_weights, data.Shapes);
                }
                if (_expression) MetaMapping.FaceShapes(_weights, data.Shapes);
                return;
            }
            if (_eye)
            {
                Mapping.Eyes(_weights, data.Eye);
                Mapping.EyeShapes(_weights, data.Shapes);
            }
            if (_expression) Mapping.FaceShapes(_weights, data.Shapes);
        }

        public override void Teardown()
        {
            _receiver?.Dispose();
            _receiver = null;
        }
    }
}
