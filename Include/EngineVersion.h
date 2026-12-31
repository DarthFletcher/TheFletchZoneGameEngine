#pragma once
#pragma once

#include <format>
#include <string>
#include <string_view>

namespace EngineVersion
{
    inline constexpr std::string_view ProductName = "TFZ Engine";
    inline constexpr std::string_view FullName = "TheFletchZone Game Engine";
    inline constexpr std::string_view Developer = "TheFletchZone";
    inline constexpr int Major = 0;
    inline constexpr int Minor = 3;
    inline constexpr int Patch = 0;
    inline constexpr std::string_view DevelopmentStage = "Alpha";

    // Formats the centralized numeric version components for UI and log output.
    inline std::string GetVersionString()
    {
        return std::format("{}.{}.{}", Major, Minor, Patch);
    }

    inline std::string GetWindowTitle()
    {
        return std::format("{} v{} {}", ProductName, GetVersionString(), DevelopmentStage);
    }

    // Returns the build configuration selected by the active compiler configuration.
    inline constexpr std::string_view GetBuildConfiguration()
    {
#ifdef _DEBUG
        return "Debug";
#else
        return "Release";
#endif
    }

    // Returns a readable target architecture for supported Visual C++ builds.
    inline constexpr std::string_view GetArchitecture()
    {
#if defined(_M_X64) || defined(__x86_64__)
        return "x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
        return "ARM64";
#elif defined(_M_IX86) || defined(__i386__)
        return "x86";
#else
        return "Unknown";
#endif
    }

    // Returns the compiler-provided source compilation date.
    inline constexpr std::string_view GetCompilationDate()
    {
        return __DATE__;
    }

    // Returns the compiler-provided source compilation time.
    inline constexpr std::string_view GetCompilationTime()
    {
        return __TIME__;
    }
}
