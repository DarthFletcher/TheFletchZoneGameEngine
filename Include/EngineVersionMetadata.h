#ifndef TFZ_ENGINE_VERSION_METADATA_H
#define TFZ_ENGINE_VERSION_METADATA_H

// Keep this header limited to preprocessor-compatible values so both C++ and
// the Windows resource compiler consume the same version and branding data.
#define TFZ_VERSION_MAJOR 0
#define TFZ_VERSION_MINOR 3
#define TFZ_VERSION_PATCH 0
#define TFZ_VERSION_BUILD 0

#define TFZ_STAGE_ALPHA 1
#define TFZ_STAGE_BETA 2
#define TFZ_STAGE_RELEASE 3
#define TFZ_VERSION_STAGE TFZ_STAGE_ALPHA

#if TFZ_VERSION_STAGE == TFZ_STAGE_ALPHA
#define TFZ_VERSION_STAGE_NAME "Alpha"
#define TFZ_VERSION_STAGE_IS_PRERELEASE 1
#define TFZ_PRODUCT_VERSION_STRING "0.3.0 Alpha"
#elif TFZ_VERSION_STAGE == TFZ_STAGE_BETA
#define TFZ_VERSION_STAGE_NAME "Beta"
#define TFZ_VERSION_STAGE_IS_PRERELEASE 1
#define TFZ_PRODUCT_VERSION_STRING "0.3.0 Beta"
#elif TFZ_VERSION_STAGE == TFZ_STAGE_RELEASE
#define TFZ_VERSION_STAGE_NAME "Release"
#define TFZ_VERSION_STAGE_IS_PRERELEASE 0
#define TFZ_PRODUCT_VERSION_STRING "0.3.0 Release"
#else
#error Unsupported TFZ_VERSION_STAGE
#endif

#define TFZ_FILE_DESCRIPTION "TFZ Engine"
#define TFZ_PRODUCT_NAME "TheFletchZone Game Engine"
#define TFZ_COMPANY_NAME "TheFletchZone"
#define TFZ_INTERNAL_NAME "TFZEngine"
#define TFZ_ORIGINAL_FILENAME "TFZEngine.exe"
#ifdef RC_INVOKED
#define TFZ_LEGAL_COPYRIGHT L"\x00A9 2026 TheFletchZone. All Rights Reserved."
#else
#define TFZ_LEGAL_COPYRIGHT "\xC2\xA9 2026 TheFletchZone. All Rights Reserved."
#endif

// Keep RC version strings literal and aligned with the numeric tuple above.
#define TFZ_FILE_VERSION_STRING "0.3.0.0"

#endif
