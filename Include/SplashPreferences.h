#pragma once
#include <cmath>
#include <istream>
#include <ostream>
#include <string>

namespace Splash
{
    struct Preferences
    {
        enum Mode { Single, Sequential, RandomOne };
        enum PresentationStyle { Classic, Minimal, Cinematic, ArtworkOnly };
        enum SelectedSplash { BlackFlameSplash, DigitalForgeSplash };
        enum LoadingBarTheme { Automatic, BlackFlameBar, DigitalForgeBar };
        bool enabled = true;
        int mode = Sequential;
        int presentationStyle = Cinematic;
        int selectedSplash = BlackFlameSplash;
        int loadingBarTheme = Automatic;
        float minimum = 1.75f;
        float fade = 1.0f / 0.9f;
        bool progress = true;
        bool status = true;

        // Reject invalid manual edits before they can affect startup or fade timing.
        bool Valid() const
        {
            return mode >= Single && mode <= RandomOne &&
                presentationStyle >= Classic && presentationStyle <= ArtworkOnly &&
                selectedSplash >= BlackFlameSplash && selectedSplash <= DigitalForgeSplash &&
                loadingBarTheme >= Automatic && loadingBarTheme <= DigitalForgeBar &&
                std::isfinite(minimum) && minimum >= 0.25f && minimum <= 15.0f &&
                std::isfinite(fade) && fade >= 0.1f && fade <= 5.0f;
        }

        // Apply the complete record or restore defaults on missing or malformed input.
        static Preferences Read(std::istream& input)
        {
            Preferences p;
            std::string version, extra;
            if (!(input >> version) || (version != "TFZ-Splash-1" && version != "TFZ-Splash-2" &&
                version != "TFZ-Splash-3"))
                return {};

            if (!(input >> p.enabled >> p.mode))
                return {};
            if (version == "TFZ-Splash-2" || version == "TFZ-Splash-3")
            {
                if (!(input >> p.presentationStyle))
                    return {};
            }
            else
                p.presentationStyle = Classic;
            if (version == "TFZ-Splash-3" && !(input >> p.selectedSplash >> p.loadingBarTheme))
                return {};
            if (!(input >> p.minimum >> p.fade >> p.progress >> p.status) ||
                !p.Valid() || (input >> extra))
                return {};
            return p;
        }

        // Save durations with enough precision to restore the original float values.
        void Write(std::ostream& out) const
        {
            out.precision(9);
            out << "TFZ-Splash-3 " << enabled << ' ' << mode << ' ' << presentationStyle << ' '
                << selectedSplash << ' ' << loadingBarTheme << ' ' << minimum << ' '
                << fade << ' ' << progress << ' ' << status << '\n';
        }
    };
}
