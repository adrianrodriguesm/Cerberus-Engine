#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

namespace cerberus
{
	// Keeps generated asset names short enough for Windows' 260-character path limit. A name longer than
	// maxLength keeps its prefix and ends with a hash of the full name, so the result is deterministic
	// (stable across re-imports) and two different long names never share a path.
	inline std::string MakeBoundedAssetName(const std::string& name, size_t maxLength)
	{
		constexpr size_t HashSuffixLength = 9; // '_' plus 8 hex digits
		if (name.size() <= maxLength || maxLength <= HashSuffixLength)
		{
			return name;
		}

		uint32_t hash = 2166136261u;
		for (const char character : name)
		{
			hash = (hash ^ static_cast<uint8_t>(character)) * 16777619u;
		}

		char suffix[HashSuffixLength + 1];
		snprintf(suffix, sizeof(suffix), "_%08x", hash);
		return name.substr(0, maxLength - HashSuffixLength) + suffix;
	}
}
