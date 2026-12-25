#pragma once
#include <cstdint>
struct IDirect3DBaseTexture9;

// Replays the render command stream on the d3d thread, stand-in for the game's 0xD20360.
namespace CommandStream
{
	// swaps the 2D texture the game uses as its default cubemap for a real one, nullptr = leave it (see FixDefaultCubemap)
	extern IDirect3DBaseTexture9* (*FixCubemapTexture)(IDirect3DBaseTexture9* texture);

	void __cdecl Replay();
	// render_stream::has_data for the game's own replayer
	bool __cdecl HasData();
}
