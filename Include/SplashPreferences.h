#pragma once
#include <cmath>
#include <cctype>
#include <istream>
#include <iomanip>
#include <ostream>
#include <string>

namespace Splash
{
    struct Preferences
    {
        enum Mode { Single, Sequential, RandomOne };
        enum PresentationStyle { Classic, Minimal, Cinematic, ArtworkOnly };
        enum SelectedSplash { BlackFlameSplash, DigitalForgeSplash, CustomSplash };
        enum LoadingBarTheme { Automatic, BlackFlameBar, DigitalForgeBar };
        enum TransitionEffect { NoTransition, Crossfade, FadeThroughBlack };
        bool enabled = true;
        int mode = Sequential;
        int presentationStyle = Cinematic;
        int selectedSplash = BlackFlameSplash;
        int loadingBarTheme = Automatic;
        int transitionEffect = NoTransition;
        float transitionDuration = 0.75f;
        std::string customImageFilename;
        int customImageWidth = 0;
        int customImageHeight = 0;
        float minimum = 1.75f;
        float fade = 1.0f / 0.9f;
        bool progress = true;
        bool status = true;

        // Reject invalid manual edits before they can affect startup or fade timing.
        bool Valid() const
        {
            bool pngFilename = customImageFilename.size() >= 4;
            if (pngFilename)
            {
                const std::string extension = customImageFilename.substr(customImageFilename.size() - 4);
                pngFilename = extension[0] == '.' && std::tolower(static_cast<unsigned char>(extension[1])) == 'p' &&
                    std::tolower(static_cast<unsigned char>(extension[2])) == 'n' &&
                    std::tolower(static_cast<unsigned char>(extension[3])) == 'g';
            }
            return mode >= Single && mode <= RandomOne &&
                presentationStyle >= Classic && presentationStyle <= ArtworkOnly &&
                selectedSplash >= BlackFlameSplash && selectedSplash <= CustomSplash &&
                loadingBarTheme >= Automatic && loadingBarTheme <= DigitalForgeBar &&
                transitionEffect >= NoTransition && transitionEffect <= FadeThroughBlack &&
                std::isfinite(transitionDuration) && transitionDuration >= 0.10f && transitionDuration <= 3.00f &&
                (selectedSplash != CustomSplash || (mode == Single && !customImageFilename.empty())) &&
                (customImageFilename.empty()
                    ? customImageWidth == 0 && customImageHeight == 0
                    : customImageFilename.size() <= 255 &&
                        customImageFilename.find_first_of("/\\:") == std::string::npos &&
                        customImageFilename != "." && customImageFilename != ".." &&
                        pngFilename &&
                        customImageWidth > 0 && customImageWidth <= 16384 &&
                        customImageHeight > 0 && customImageHeight <= 16384 &&
                        static_cast<long long>(customImageWidth) * customImageHeight <= 100000000LL) &&
                std::isfinite(minimum) && minimum >= 0.25f && minimum <= 15.0f &&
                std::isfinite(fade) && fade >= 0.1f && fade <= 5.0f;
        }

        // Apply the complete record or restore defaults on missing or malformed input.
        static Preferences Read(std::istream& input)
        {
            Preferences p;
            std::string version, extra;
            if (!(input >> version) || (version != "TFZ-Splash-1" && version != "TFZ-Splash-2" &&
                version != "TFZ-Splash-3" && version != "TFZ-Splash-4" && version != "TFZ-Splash-5"))
                return {};

            if (!(input >> p.enabled >> p.mode))
                return {};
            if (version == "TFZ-Splash-2" || version == "TFZ-Splash-3" || version == "TFZ-Splash-4" || version == "TFZ-Splash-5")
            {
                if (!(input >> p.presentationStyle))
                    return {};
            }
            else
                p.presentationStyle = Classic;
            if ((version == "TFZ-Splash-3" || version == "TFZ-Splash-4" || version == "TFZ-Splash-5") &&
                !(input >> p.selectedSplash >> p.loadingBarTheme))
                return {};
            if ((version == "TFZ-Splash-4" || version == "TFZ-Splash-5") && !(input >> std::quoted(p.customImageFilename) >>
                p.customImageWidth >> p.customImageHeight))
                return {};
            if (!(input >> p.minimum >> p.fade >> p.progress >> p.status) ||
                (version == "TFZ-Splash-5" && !(input >> p.transitionEffect >> p.transitionDuration)) ||
                !p.Valid() || (input >> extra))
                return {};
            return p;
        }

        // Save durations with enough precision to restore the original float values.
        void Write(std::ostream& out) const
        {
            out.precision(9);
            out << "TFZ-Splash-5 " << enabled << ' ' << mode << ' ' << presentationStyle << ' '
                << selectedSplash << ' ' << loadingBarTheme << ' ' << std::quoted(customImageFilename) << ' '
                << customImageWidth << ' ' << customImageHeight << ' ' << minimum << ' '
                << fade << ' ' << progress << ' ' << status << ' ' << transitionEffect << ' '
                << transitionDuration << '\n';
        }
    };
}
