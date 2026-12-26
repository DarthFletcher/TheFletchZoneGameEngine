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
        bool enabled = true;
        int mode = Sequential;
        float minimum = 1.75f;
        float fade = 1.0f / 0.9f;
        bool progress = true;
        bool status = true;

        // Reject invalid manual edits before they can affect startup or fade timing.
        bool Valid() const
        {
            return mode >= Single && mode <= RandomOne &&
                std::isfinite(minimum) && minimum >= 0.25f && minimum <= 15.0f &&
                std::isfinite(fade) && fade >= 0.1f && fade <= 5.0f;
        }

        // Apply the complete record or restore defaults on missing or malformed input.
        static Preferences Read(std::istream& input)
        {
            Preferences p;
            std::string version, extra;
            if (!(input >> version >> p.enabled >> p.mode >> p.minimum >> p.fade
                        >> p.progress >> p.status) || version != "TFZ-Splash-1" ||
                !p.Valid() || (input >> extra))
                return {};
            return p;
        }

        // Save durations with enough precision to restore the original float values.
        void Write(std::ostream& out) const
        {
            out.precision(9);
            out << "TFZ-Splash-1 " << enabled << ' ' << mode << ' ' << minimum
                << ' ' << fade << ' ' << progress << ' ' << status << '\n';
        }
    };
}
