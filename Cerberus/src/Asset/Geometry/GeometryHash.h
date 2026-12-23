#pragma once

#include <bit>
#include <cstdint>
#include <span>

namespace cerberus
{
	struct MeshVertex;
	struct MeshTriangleIndices;
	class Submesh;

	// Use the original builder input order, before level-zero extraction rewrites the triangles.
	[[nodiscard]] uint64_t ComputeGeometryHash(std::span<const MeshVertex> vertices,
											 std::span<const MeshTriangleIndices> triangles,
											 std::span<const Submesh> submeshes);

	namespace GeometryHash
	{
		// FNV-1a over little-endian fields, independent of struct padding and host byte order.
		constexpr uint64_t HashSeed = 14695981039346656037ull;
		constexpr uint64_t HashPrime = 1099511628211ull;

		inline void HashByte(uint64_t& hash, uint8_t value)
		{
			hash = (hash ^ value) * HashPrime;
		}

		inline void HashUint32(uint64_t& hash, uint32_t value)
		{
			for (uint32_t shift = 0; shift < 32; shift += 8)
			{
				HashByte(hash, static_cast<uint8_t>(value >> shift));
			}
		}

		inline void HashUint64(uint64_t& hash, uint64_t value)
		{
			HashUint32(hash, static_cast<uint32_t>(value));
			HashUint32(hash, static_cast<uint32_t>(value >> 32));
		}

		inline void HashFloat(uint64_t& hash, float value)
		{
			HashUint32(hash, std::bit_cast<uint32_t>(value));
		}
	}
}
