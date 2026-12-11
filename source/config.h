#pragma once
/* GitLab release providing the updated Lua modules. */
#define GITLAB_PROJECT  "rushinz%2Fseedsow-semi-untethered"
#define GITLAB_RELEASE_API "https://gitlab.com/api/v4/projects/" GITLAB_PROJECT "/releases/permalink/latest"

/* Artemis launcher release asset — all files are written to save:/ root. */
#define ARTEMIS_RELEASE_ARCHIVE "https://github.com/alula/switch-artemis-launcher/releases/latest/download/seedsow_save.zip"
#define ARTEMIS_FILES \
    "exploita.lua", "http.lua", "inject.iet", "inject.lua", \
    "proggy.ttf", "save9999.dat", "saveg.dat", "system.dat", "core.lua"
#define ARTEMIS_FILE_COUNT 9

/* kaiHEN GitHub releases API. */
#define KAIHEN_RELEASES_API "https://api.github.com/repos/ouncebrew/kaihen/releases/latest"

/* Credit shown in the UI. */
#define SAVE_CREDIT      "Malev0"
#define SAVE_CREDIT_REPO "seedsow-fs-kaihen"
