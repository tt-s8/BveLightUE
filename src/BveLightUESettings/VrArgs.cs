// The VR settings of the "VR" tab (docs/VR.md). They live inside [UE] Args as -BlVr... tokens
// (the Unreal application reads them from its command line, BveVr.cpp), so this file reads and
// rewrites single tokens of that one ini value: every other token the user wrote by hand
// (-BlDlss, -BlDlssDir="...", ...) stays exactly as it is. A token whose value is the default
// is taken out instead of written, so Args stays short. Changing Args while BVE runs restarts
// only the Unreal application (BveSettings.cpp: the -BlVr... tokens are not live settings).
using System;
using System.Collections.Generic;

namespace BveLightUESettings
{
    internal static class VrArgs
    {
        // what main.cpp uses when [UE] Args is not in the file
        private const string DefaultArgs = "-RenderOffscreen";

        private static string Current()
        {
            return Ini.Read("UE", "Args") ?? DefaultArgs;
        }

        // Splits a command line into its tokens; a quoted part (with its quotes) stays in its token.
        private static List<string> Tokenize(string line)
        {
            var tokens = new List<string>();
            int i = 0;
            while (i < line.Length)
            {
                while (i < line.Length && char.IsWhiteSpace(line[i])) i++;
                if (i >= line.Length) break;
                int start = i;
                bool quoted = false;
                while (i < line.Length && (quoted || !char.IsWhiteSpace(line[i])))
                {
                    if (line[i] == '"') quoted = !quoted;
                    i++;
                }
                tokens.Add(line.Substring(start, i - start));
            }
            return tokens;
        }

        // The name of a token ("-BlVrPanelDist=70" -> "-BlVrPanelDist", "-vr" -> "-vr").
        private static string NameOf(string token)
        {
            int eq = token.IndexOf('=');
            return eq < 0 ? token : token.Substring(0, eq);
        }

        private static bool Is(string token, string name)
        {
            return string.Equals(NameOf(token), name, StringComparison.OrdinalIgnoreCase);
        }

        private static string Join(List<string> tokens)
        {
            return string.Join(" ", tokens.ToArray());
        }

        // The controller assignments used to be shared tokens (-BlVrKeyPowerUp drove both
        // the right trigger and right stick up). Each control has its own token now; a
        // per-control token that is not there yet reads through to the shared token it came
        // from, so an existing Args shows (and keeps) its meaning in the VR tab. The
        // defaults are the one-handle ones the VR tab shows; they are only written out
        // explicitly when a row is put back to its default while a shared token remains
        // (taking the token out would let the shared value back in).
        private static readonly string[,] LegacyBindings =
        {
            { "-BlVrKeyRightTrigger", "-BlVrKeyPowerUp", "Z" },
            { "-BlVrKeyRightStickUp", "-BlVrKeyPowerUp", "Z" },
            { "-BlVrKeyRightStickDown", "-BlVrKeyPowerDown", "A" },
            { "-BlVrKeyLeftTrigger", "-BlVrKeyBrakeUp", "Q" },
            { "-BlVrKeyLeftStickDown", "-BlVrKeyBrakeUp", "Q" },
            { "-BlVrKeyLeftStickUp", "-BlVrKeyBrakeDown", "A" },
            { "-BlVrKeyButtonA", "-BlVrKeyHorn", "Enter" },
            { "-BlVrKeyButtonB", "-BlVrKeyAts", "Space" },
            { "-BlVrKeyButtonX", "-BlVrKeyReverserF", "Up" },
            { "-BlVrKeyButtonY", "-BlVrKeyReverserB", "Down" },
            { "-BlVrKeyRightStickClick", "-BlVrKeyReset1", "Delete" },
            { "-BlVrKeyLeftStickClick", "-BlVrKeyReset2", "End" },
        };

        private static string ReadToken(string name)
        {
            foreach (string t in Tokenize(Current()))
                if (Is(t, name))
                {
                    int eq = t.IndexOf('=');
                    return eq < 0 ? "" : t.Substring(eq + 1).Trim('"');
                }
            return null;
        }

        // The value of "-Name=value" in Args, or null when the token is not there (with the
        // legacy shared-token read-through above for the controller assignments).
        public static string Read(string name)
        {
            string value = ReadToken(name);
            if (value != null) return value;
            for (int i = 0; i < LegacyBindings.GetLength(0); i++)
                if (string.Equals(LegacyBindings[i, 0], name, StringComparison.OrdinalIgnoreCase))
                    return ReadToken(LegacyBindings[i, 1]);
            return null;
        }

        // Sets "-Name=value", replacing the token where it stands (appended when it is new);
        // value null takes the token out (the default needs no token).
        public static void Write(string name, string value)
        {
            if (value == null)
                for (int i = 0; i < LegacyBindings.GetLength(0); i++)
                    if (string.Equals(LegacyBindings[i, 0], name, StringComparison.OrdinalIgnoreCase)
                        && ReadToken(LegacyBindings[i, 1]) != null)
                        value = LegacyBindings[i, 2];  // explicit default, see above
            List<string> tokens = Tokenize(Current());
            bool done = false;
            for (int i = tokens.Count - 1; i >= 0; i--)
            {
                if (!Is(tokens[i], name)) continue;
                if (value == null || done) tokens.RemoveAt(i);
                else { tokens[i] = name + "=" + value; done = true; }
            }
            if (value != null && !done) tokens.Add(name + "=" + value);
            Ini.Write("UE", "Args", Join(tokens));
        }

        // VR display itself: -BveVR -vr in Args (and no -RenderOffscreen, which would keep the
        // application windowless). Turning it off takes both out and puts -RenderOffscreen back.
        public static bool VrEnabled()
        {
            foreach (string t in Tokenize(Current()))
                if (Is(t, "-BveVR")) return true;
            return false;
        }

        public static void SetVrEnabled(bool on)
        {
            List<string> tokens = Tokenize(Current());
            tokens.RemoveAll(delegate(string t)
            {
                return Is(t, "-BveVR") || Is(t, "-vr") || Is(t, "-RenderOffscreen");
            });
            if (on) { tokens.Insert(0, "-vr"); tokens.Insert(0, "-BveVR"); }
            else tokens.Insert(0, "-RenderOffscreen");
            Ini.Write("UE", "Args", Join(tokens));
        }
    }
}
