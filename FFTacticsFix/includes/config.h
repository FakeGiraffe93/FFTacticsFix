#include <wtypes.h>

struct GameConfig
{
	bool PreferMovies = false;
	bool DisableFilter = false;
	int RenderScale = 4;
	bool HudAtEdges = true;
};

extern GameConfig Config;