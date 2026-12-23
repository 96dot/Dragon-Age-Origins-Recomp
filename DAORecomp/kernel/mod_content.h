#pragma once
// Mods' add-ins offered to the game as downloadable content (kernel/xam.cpp): the
// game lists them with the installed DLC packages and loads each from its mod's
// addins/ folder (mods/mods.h), read-only, as it does a DLC package.

namespace dao::kernel
{
    struct ModContent
    {
        std::string fileName;            // the content name the game sees (content::IsContentName)
        std::filesystem::path folder;    // the mod's addins/ folder
        std::string displayName;         // the mod's name (UTF-8)
    };

    // Before the game starts.
    void SetModContent(std::vector<ModContent> packages);
}
