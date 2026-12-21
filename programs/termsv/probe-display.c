/* RDP logical-mode integration probe. Run on an idle RDP desktop. */
#include <windows.h>
#include <stdio.h>

static BOOL same_mode(const DEVMODEW *a, const DEVMODEW *b)
{
    return a->dmPelsWidth == b->dmPelsWidth && a->dmPelsHeight == b->dmPelsHeight &&
           a->dmBitsPerPel == b->dmBitsPerPel && a->dmDisplayFrequency == b->dmDisplayFrequency;
}

int main(void)
{
    DEVMODEW original = {0}, registry = {0}, mode = {0}, current = {0};
    const DWORD depths[] = {8, 16};
    DWORD i, j;
    BOOL found;
    LONG ret;
    int failures = 0;

    original.dmSize = registry.dmSize = mode.dmSize = current.dmSize = sizeof(DEVMODEW);
    if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &original) ||
        !EnumDisplaySettingsW(NULL, ENUM_REGISTRY_SETTINGS, &registry)) return 1;
    printf("Initial: %lux%lu %lu bpp at %lu Hz\n", original.dmPelsWidth,
           original.dmPelsHeight, original.dmBitsPerPel, original.dmDisplayFrequency);
    for (i = 0; i < sizeof(depths) / sizeof(depths[0]); ++i)
    {
        found = FALSE;
        for (j = 0; EnumDisplaySettingsW(NULL, j, &mode); ++j)
            if (mode.dmPelsWidth == 640 && mode.dmPelsHeight == 480 && mode.dmBitsPerPel == depths[i])
            {
                found = TRUE;
                break;
            }
        if (!found)
        {
            printf("FAIL: missing 640x480 %lu bpp\n", depths[i]);
            ++failures;
            continue;
        }
        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
        ret = ChangeDisplaySettingsW(&mode, CDS_TEST);
        if (ret || !EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current) ||
            !same_mode(&original, &current))
        {
            printf("FAIL: CDS_TEST for %lu bpp returned %ld or changed current mode\n", depths[i], ret);
            ++failures;
            goto restore;
        }
        ret = ChangeDisplaySettingsW(&mode, CDS_FULLSCREEN);
        if (ret || !EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current) || !same_mode(&mode, &current))
        {
            printf("FAIL: %lu bpp mode switch returned %ld or wrong current mode\n", depths[i], ret);
            ++failures;
        }
        else printf("PASS: 640x480 %lu bpp\n", depths[i]);
        if (!EnumDisplaySettingsW(NULL, ENUM_REGISTRY_SETTINGS, &current) || !same_mode(&registry, &current))
        {
            puts("FAIL: fullscreen modeset changed restore mode");
            ++failures;
        }
restore:
        original.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
        ret = ChangeDisplaySettingsW(&original, 0);
        if (ret || !EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current) || !same_mode(&original, &current))
        {
            printf("FAIL: restore returned %ld\n", ret);
            return 1;
        }
    }
    printf("Mode probe: %d failure(s)\n", failures);
    return !!failures;
}
