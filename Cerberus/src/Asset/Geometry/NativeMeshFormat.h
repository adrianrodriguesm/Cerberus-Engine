#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace cerberus::NativeMeshFile::V2
{
	// Encode fields individually in little-endian order, preserving IEEE 754 bits.
	// Layout assertions document disk offsets. Runtime types and padding are never serialized.
	static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

	constexpr uint32_t FileVersion = 2;
	constexpr uint32_t HierarchyVersion = 1;
	// Bump when generation changes without a corresponding settings or dependency version change.
	constexpr uint32_t BuilderVersion = 1;
	constexpr uint64_t SectionAlignment = 16;

	// Section and page offsets are absolute file byte offsets. Sizes exclude trailing alignment.
	// Checksums use FNV-1a 64. The header covers its first 56 bytes, the base covers BaseGeometrySize bytes.
	struct NativeMeshHeader
	{
		uint32_t Magic = 0x48534D43; // CMSH
		uint32_t Version = FileVersion;
		uint32_t HeaderSize = 64;
		uint32_t Flags = 0;
		uint64_t FileSize = 0;
		uint64_t BaseGeometryOffset = 64;
		uint64_t BaseGeometrySize = 0;
		uint64_t BaseChecksum = 0;
		uint64_t HierarchyOffset = 0;
		uint64_t HeaderChecksum = 0;
	};
	static_assert(sizeof(NativeMeshHeader) == 64);
	static_assert(offsetof(NativeMeshHeader, FileSize) == 16);
	static_assert(offsetof(NativeMeshHeader, BaseGeometryOffset) == 24);
	static_assert(offsetof(NativeMeshHeader, BaseGeometrySize) == 32);
	static_assert(offsetof(NativeMeshHeader, BaseChecksum) == 40);
	static_assert(offsetof(NativeMeshHeader, HierarchyOffset) == 48);
	static_assert(offsetof(NativeMeshHeader, HeaderChecksum) == 56);

	// Packed arrays follow in order: vertices, triangles in builder input order, submeshes, name bytes.
	struct BaseGeometryHeader
	{
		uint32_t VertexCount = 0;
		uint32_t TriangleCount = 0;
		uint32_t SubmeshCount = 0;
		uint32_t MaterialSlotCount = 0;
		uint64_t StringTableSize = 0;
		uint64_t GeometryHash = 0;
	};
	static_assert(sizeof(BaseGeometryHeader) == 32);
	static_assert(offsetof(BaseGeometryHeader, StringTableSize) == 16);
	static_assert(offsetof(BaseGeometryHeader, GeometryHash) == 24);

	struct NativeVertex
	{
		std::array<float, 3> Position{};
		std::array<float, 3> Normal{};
		std::array<float, 3> Tangent{};
		std::array<float, 3> Binormal{};
		std::array<float, 2> Texcoord{};
	};
	static_assert(sizeof(NativeVertex) == 56);
	static_assert(offsetof(NativeVertex, Texcoord) == 48);

	struct NativeTriangle
	{
		std::array<uint32_t, 3> Indices{}; // Relative to BaseVertex.
	};
	static_assert(sizeof(NativeTriangle) == 12);

	struct NativeSubmesh
	{
		uint32_t BaseVertex = 0;
		uint32_t BaseIndex = 0; // BaseIndex and IndexCount count scalar indices.
		uint32_t MaterialIndex = 0;
		uint32_t IndexCount = 0;
		uint32_t VertexCount = 0;
		std::array<float, 16> Transform{}; // Column-major.
		// Byte ranges relative to the string table, without terminators.
		uint32_t NodeNameOffset = 0;
		uint32_t NodeNameLength = 0;
		uint32_t MeshNameOffset = 0;
		uint32_t MeshNameLength = 0;
	};
	static_assert(sizeof(NativeSubmesh) == 100);
	static_assert(offsetof(NativeSubmesh, Transform) == 20);
	static_assert(offsetof(NativeSubmesh, NodeNameOffset) == 84);
	static_assert(offsetof(NativeSubmesh, MeshNameOffset) == 92);

	// HierarchySize includes this header, both directory arrays, zero alignment gaps and page data.
	// Hash the entire section for HierarchyChecksum, skipping the checksum field itself.
	struct HierarchyHeader
	{
		uint32_t Version = HierarchyVersion;
		uint32_t BuilderRevision = BuilderVersion;
		uint32_t MeshoptimizerVersion = 0;
		uint32_t HierarchyCount = 0;
		uint64_t BuildSettingsHash = 0;
		uint64_t SourceGeometryHash = 0;
		uint64_t HierarchySize = 0;
		uint32_t PageCount = 0;
		uint32_t Reserved = 0;
		uint64_t DirectorySize = 0; // Bytes of entries followed by page descriptors.
		uint64_t HierarchyChecksum = 0;
	};
	static_assert(sizeof(HierarchyHeader) == 64);
	static_assert(offsetof(HierarchyHeader, BuildSettingsHash) == 16);
	static_assert(offsetof(HierarchyHeader, SourceGeometryHash) == 24);
	static_assert(offsetof(HierarchyHeader, HierarchySize) == 32);
	static_assert(offsetof(HierarchyHeader, PageCount) == 40);
	static_assert(offsetof(HierarchyHeader, DirectorySize) == 48);
	static_assert(offsetof(HierarchyHeader, HierarchyChecksum) == 56);

	// One entry per submesh in base order, including empty submeshes.
	struct NativeHierarchyEntry
	{
		uint32_t ClusterCount = 0;
		uint32_t GroupCount = 0;
		uint32_t NodeCount = 0;
		uint32_t RootCount = 0; // The first RootCount nodes are roots in level order.
		uint32_t VertexReferenceCount = 0;
		uint32_t LocalTriangleByteCount = 0;
		uint32_t FirstPage = 0; // Index into the shared page directory.
		uint32_t PageCount = 0;
	};
	static_assert(sizeof(NativeHierarchyEntry) == 32);
	static_assert(offsetof(NativeHierarchyEntry, FirstPage) == 24);

	enum class GeometryPageType : uint32_t
	{
		Invalid = 0,
		Clusters = 1,
		Groups = 2,
		Nodes = 3,
		VertexReferences = 4,
		LocalTriangles = 5
	};

	// Element ranges address the prototype's typed array. References are uint32_t, local indices are bytes.
	struct NativeGeometryPage
	{
		uint64_t Offset = 0;
		uint64_t Size = 0;
		GeometryPageType Type = GeometryPageType::Invalid;
		uint32_t FirstElement = 0;
		uint32_t ElementCount = 0;
		uint32_t Reserved = 0;
	};
	static_assert(sizeof(NativeGeometryPage) == 32);
	static_assert(offsetof(NativeGeometryPage, Type) == 16);
	static_assert(offsetof(NativeGeometryPage, FirstElement) == 20);
	static_assert(offsetof(NativeGeometryPage, ElementCount) == 24);

	// All hierarchy indices and ranges are prototype-relative, independent of page boundaries.
	struct NativeCluster
	{
		uint32_t GroupIndex = 0;
		int32_t RefinedGroupIndex = -1;
		std::array<float, 4> BoundingSphere{};
		std::array<float, 3> ConeAxis{};
		float ConeCutoff = 0.0f;
		uint32_t VertexReferenceOffset = 0;
		uint32_t VertexCount = 0;
		uint32_t LocalTriangleByteOffset = 0; // Byte offset, three bytes per triangle.
		uint32_t TriangleCount = 0;
	};
	static_assert(sizeof(NativeCluster) == 56);
	static_assert(offsetof(NativeCluster, BoundingSphere) == 8);
	static_assert(offsetof(NativeCluster, ConeCutoff) == 36);
	static_assert(offsetof(NativeCluster, VertexReferenceOffset) == 40);
	static_assert(offsetof(NativeCluster, LocalTriangleByteOffset) == 48);

	struct NativeClusterGroup
	{
		uint32_t FirstCluster = 0;
		uint32_t ClusterCount = 0;
		uint32_t Level = 0;
		std::array<float, 4> SimplifiedBoundingSphere{};
		float SimplifiedGeometricError = 0.0f;
	};
	static_assert(sizeof(NativeClusterGroup) == 32);
	static_assert(offsetof(NativeClusterGroup, SimplifiedBoundingSphere) == 12);
	static_assert(offsetof(NativeClusterGroup, SimplifiedGeometricError) == 28);

	struct NativeClusterBVHNode
	{
		std::array<float, 4> BoundingSphere{};
		float GeometricError = 0.0f;
		int32_t GroupIndex = -1;
		uint32_t FirstChild = 0;
		uint32_t ChildCount = 0;
	};
	static_assert(sizeof(NativeClusterBVHNode) == 32);
	static_assert(offsetof(NativeClusterBVHNode, GeometricError) == 16);
	static_assert(offsetof(NativeClusterBVHNode, GroupIndex) == 20);
	static_assert(offsetof(NativeClusterBVHNode, FirstChild) == 24);
}
