#ifndef FO4_SSGI_CONTRACTS
#define FO4_SSGI_CONTRACTS

#include "FO4/GBuffer.hlsli"

namespace ScreenSpaceGI
{
	// FO4: native VB-GTAO consumer readiness belongs to b10, not b7.
	cbuffer Consumer : register(b10)
	{
		bool Enabled;
		uint pad0;
		uint pad1;
		uint pad2;
	};
}
#endif
