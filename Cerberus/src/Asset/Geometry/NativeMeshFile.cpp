#include "pch.h"
#include "NativeMeshFile.h"
#include "Asset/ClusterHierarchy/ClusterHierarchyBuilder.h"
#include "Asset/ClusterHierarchy/ClusterLodValidation.h"
#include "Core/UUID.h"
#include "Asset/Geometry/GeometryHash.h"
#include "Asset/Geometry/MeshProcessing.h"
#include "Asset/Geometry/NativeMeshFormat.h"

#include <meshoptimizer.h>
#include <glm/gtc/type_ptr.hpp>

#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace cerberus
{
	namespace NativeMeshFile
	{
		namespace
		{
			static_assert(std::is_trivially_copyable_v<MeshVertex>);
			static_assert(std::is_trivially_copyable_v<MeshTriangleIndices>);
			static_assert(std::is_trivially_copyable_v<GPUMeshletBounds>);
			static_assert(std::is_trivially_copyable_v<ClusterIndexRange>);
			static_assert(std::is_trivially_copyable_v<ClusterLocalGeometryRange>);

			struct FilePrefix
			{
				uint32_t Magic = 0;
				uint32_t Version = 0;
			};
			static_assert(sizeof(FilePrefix) == 8);
			static_assert(std::endian::native == std::endian::little);
			static_assert(V2::NativeMeshHeader{}.Magic == Magic);
			static_assert(offsetof(V2::NativeMeshHeader, Version) == offsetof(FilePrefix, Version));

			struct HeaderV1
			{
				uint32_t Magic = NativeMeshFile::Magic;
				uint32_t Version = VersionV1;
				uint32_t VertexCount = 0;
				uint32_t TriangleCount = 0;
				uint32_t SubmeshCount = 0;
				uint32_t MeshletBoundsCount = 0;
				uint32_t ClusterIndexRangeCount = 0;
				uint32_t MeshletVertexReferenceCount = 0;
				uint32_t MeshletLocalTriangleCount = 0;
				uint32_t ClusterLocalGeometryRangeCount = 0;
				uint32_t MaterialSlotCount = 0;
				uint32_t Reserved = 0;
			};
			static_assert(sizeof(HeaderV1) == 48);
			static_assert(offsetof(HeaderV1, Version) == offsetof(FilePrefix, Version));

			// V1 covers the payload. V2 checks the header, base and hierarchy independently.
			uint64_t UpdateChecksum(uint64_t checksum, const void* bytes, size_t size)
			{
				const uint8_t* data = static_cast<const uint8_t*>(bytes);
				for (size_t i = 0; i < size; ++i)
				{
					checksum = (checksum ^ data[i]) * 1099511628211ull;
				}
				return checksum;
			}
			constexpr uint64_t ChecksumSeed = 14695981039346656037ull;

			class ChecksummedWriter
			{
			public:
				explicit ChecksummedWriter(std::ostream& stream, uint64_t seed = ChecksumSeed) : m_Stream(stream), m_Checksum(seed) {}

				void WriteRaw(const void* bytes, size_t size)
				{
					m_Stream.write(static_cast<const char*>(bytes), static_cast<std::streamsize>(size));
					m_Checksum = UpdateChecksum(m_Checksum, bytes, size);
				}
				template<typename T>
				void WriteValue(const T& value) { WriteRaw(&value, sizeof(T)); }
				template<typename T>
				void WriteArray(const std::vector<T>& values)
				{
					if (!values.empty())
					{
						WriteRaw(values.data(), values.size() * sizeof(T));
					}
				}
				uint64_t GetChecksum() const { return m_Checksum; }

			private:
				std::ostream& m_Stream;
				uint64_t m_Checksum;
			};

			class BoundedReader
			{
			public:
				BoundedReader(const uint8_t* data, size_t size) : m_Data(data), m_Size(size) {}

				bool ReadRaw(void* destination, size_t size)
				{
					if (size > m_Size - m_Offset)
					{
						return false;
					}
					if (size != 0)
					{
						std::memcpy(destination, m_Data + m_Offset, size);
					}
					m_Offset += size;
					return true;
				}
				template<typename T>
				bool ReadValue(T& value) { return ReadRaw(&value, sizeof(T)); }
				template<typename T>
				bool ReadArray(std::vector<T>& values, uint32_t count)
				{
					// Reject counts that cannot fit in the remaining bytes before allocating anything.
					if (static_cast<uint64_t>(count) * sizeof(T) > m_Size - m_Offset)
					{
						return false;
					}
					values.resize(count);
					return ReadRaw(values.data(), static_cast<size_t>(count) * sizeof(T));
				}
				bool ReadString(std::string& text)
				{
					uint32_t length = 0;
					if (!ReadValue(length) || length > m_Size - m_Offset)
					{
						return false;
					}
					text.assign(reinterpret_cast<const char*>(m_Data + m_Offset), length);
					m_Offset += length;
					return true;
				}
				size_t GetOffset() const { return m_Offset; }

			private:
				const uint8_t* m_Data;
				size_t m_Size;
				size_t m_Offset = 0;
			};

			bool IsValidRange(uint64_t offset, uint64_t size, uint64_t capacity)
			{
				return offset <= capacity && size <= capacity - offset;
			}

			// Compare against the next aligned position without rounding a potentially overflowing offset up.
			bool IsNextSection(uint64_t previousEnd, uint64_t offset)
			{
				return offset >= previousEnd && offset - previousEnd < V2::SectionAlignment &&
					offset % V2::SectionAlignment == 0;
			}

			bool ValidateBaseGeometryLayout(std::span<const uint8_t> bytes, V2::BaseGeometryHeader& base,
											std::span<const uint8_t>& submeshBytes, std::string& errorMessage)
			{
				BoundedReader reader(bytes.data(), bytes.size());
				if (!reader.ReadValue(base))
				{
					errorMessage = "truncated v2 base geometry header";
					return false;
				}

				// All array counts are 32-bit. Only the string table size can overflow a 64-bit sum.
				const uint64_t submeshOffset = sizeof(base) + uint64_t(base.VertexCount) * sizeof(V2::NativeVertex) +
					uint64_t(base.TriangleCount) * sizeof(V2::NativeTriangle);
				const uint64_t submeshSize = uint64_t(base.SubmeshCount) * sizeof(V2::NativeSubmesh);
				const uint64_t stringOffset = submeshOffset + submeshSize;
				if (stringOffset > bytes.size() || base.StringTableSize != bytes.size() - stringOffset)
				{
					errorMessage = "v2 base geometry arrays do not match the section size";
					return false;
				}

				submeshBytes = bytes.subspan(submeshOffset, submeshSize);
				BoundedReader submeshes(submeshBytes.data(), submeshBytes.size());
				for (uint32_t i = 0; i < base.SubmeshCount; ++i)
				{
					V2::NativeSubmesh submesh;
					if (!submeshes.ReadValue(submesh) ||
						!IsValidRange(submesh.BaseVertex, submesh.VertexCount, base.VertexCount) ||
						submesh.BaseIndex % 3 != 0 || submesh.IndexCount % 3 != 0 ||
						!IsValidRange(submesh.BaseIndex / 3, submesh.IndexCount / 3, base.TriangleCount) ||
						!IsValidRange(submesh.BaseIndex, submesh.IndexCount, std::numeric_limits<uint32_t>::max()) ||
						(submesh.IndexCount != 0 && submesh.VertexCount == 0) ||
						(submesh.MaterialIndex != 0 && submesh.MaterialIndex >= base.MaterialSlotCount) ||
						!IsValidRange(submesh.NodeNameOffset, submesh.NodeNameLength, base.StringTableSize) ||
						!IsValidRange(submesh.MeshNameOffset, submesh.MeshNameLength, base.StringTableSize))
					{
						errorMessage = "invalid v2 base geometry range at submesh " + std::to_string(i);
						return false;
					}
				}
				return true;
			}

			bool ValidateGeometryPages(BoundedReader& pages, const V2::NativeHierarchyEntry& entry,
										uint64_t& previousEnd, uint64_t fileSize, std::string& errorMessage)
			{
				// Fragments of each array must cover its elements exactly once, in increasing order.
				struct PageArray
				{
					uint32_t Count;
					uint32_t Stride;
					uint32_t NextElement = 0;
				};
				// Disk page types are one-based and contiguous.
				constexpr size_t PageTypeCount = static_cast<size_t>(V2::GeometryPageType::LocalTriangles);
				std::array<PageArray, PageTypeCount> arrays = {{
					{ entry.ClusterCount, sizeof(V2::NativeCluster) },
					{ entry.GroupCount, sizeof(V2::NativeClusterGroup) },
					{ entry.NodeCount, sizeof(V2::NativeClusterBVHNode) },
					{ entry.VertexReferenceCount, sizeof(uint32_t) },
					{ entry.LocalTriangleByteCount, sizeof(uint8_t) }
				}};

				for (uint32_t i = 0; i < entry.PageCount; ++i)
				{
					V2::NativeGeometryPage page;
					if (!pages.ReadValue(page) || page.Type < V2::GeometryPageType::Clusters ||
						page.Type > V2::GeometryPageType::LocalTriangles || page.Reserved != 0)
					{
						errorMessage = "invalid v2 page descriptor " + std::to_string(entry.FirstPage + i);
						return false;
					}

					PageArray& array = arrays[static_cast<uint32_t>(page.Type) - 1];
					if (page.ElementCount == 0 || page.FirstElement != array.NextElement ||
						!IsValidRange(page.FirstElement, page.ElementCount, array.Count) ||
						page.Size != uint64_t(page.ElementCount) * array.Stride ||
						!IsNextSection(previousEnd, page.Offset) || !IsValidRange(page.Offset, page.Size, fileSize))
					{
						errorMessage = "invalid v2 page range at page " + std::to_string(entry.FirstPage + i);
						return false;
					}
					array.NextElement += page.ElementCount;
					previousEnd = page.Offset + page.Size;
				}

				for (const PageArray& array : arrays)
				{
					if (array.NextElement != array.Count)
					{
						errorMessage = "incomplete v2 page coverage";
						return false;
					}
				}
				return true;
			}

			bool ValidateHierarchyLayout(std::span<const uint8_t> bytes, uint64_t hierarchyOffset, V2::HierarchyHeader& hierarchy,
										 std::span<const uint8_t> submeshBytes, std::string& errorMessage)
			{
				const auto section = bytes.subspan(hierarchyOffset);
				BoundedReader reader(section.data(), section.size());
				if (!reader.ReadValue(hierarchy) || hierarchy.Version != V2::HierarchyVersion ||
					hierarchy.Reserved != 0 || hierarchy.HierarchySize != section.size() ||
					hierarchy.HierarchyCount != submeshBytes.size() / sizeof(V2::NativeSubmesh))
				{
					errorMessage = "invalid or unsupported v2 hierarchy header";
					return false;
				}

				const uint64_t entryBytes = uint64_t(hierarchy.HierarchyCount) * sizeof(V2::NativeHierarchyEntry);
				const uint64_t pageBytes = uint64_t(hierarchy.PageCount) * sizeof(V2::NativeGeometryPage);
				if (hierarchy.DirectorySize != entryBytes + pageBytes ||
					!IsValidRange(sizeof(hierarchy), hierarchy.DirectorySize, section.size()))
				{
					errorMessage = "invalid or truncated v2 hierarchy directory";
					return false;
				}

				BoundedReader submeshes(submeshBytes.data(), submeshBytes.size());
				BoundedReader entries(section.data() + sizeof(hierarchy), entryBytes);
				BoundedReader pages(section.data() + sizeof(hierarchy) + entryBytes, pageBytes);
				uint64_t previousEnd = hierarchyOffset + sizeof(hierarchy) + hierarchy.DirectorySize;
				uint32_t nextPage = 0;
				for (uint32_t i = 0; i < hierarchy.HierarchyCount; ++i)
				{
					V2::NativeSubmesh submesh;
					V2::NativeHierarchyEntry entry;
					if (!submeshes.ReadValue(submesh) || !entries.ReadValue(entry) ||
						!IsValidRange(entry.FirstPage, entry.PageCount, hierarchy.PageCount) ||
						(entry.FirstPage != nextPage && (entry.PageCount != 0 || entry.FirstPage != 0)))
					{
						errorMessage = "invalid v2 page directory range at submesh " + std::to_string(i);
						return false;
					}

					if (submesh.IndexCount == 0)
					{
						if (entry.ClusterCount != 0 || entry.GroupCount != 0 || entry.NodeCount != 0 || entry.RootCount != 0 ||
							entry.VertexReferenceCount != 0 || entry.LocalTriangleByteCount != 0 || entry.PageCount != 0)
						{
							errorMessage = "unexpected v2 hierarchy for empty submesh " + std::to_string(i);
							return false;
						}
						continue;
					}

					if (entry.ClusterCount == 0 || entry.GroupCount == 0 || entry.RootCount == 0 ||
						entry.RootCount > entry.NodeCount || entry.VertexReferenceCount == 0 ||
						entry.LocalTriangleByteCount == 0 || entry.LocalTriangleByteCount % 3 != 0 || entry.PageCount == 0)
					{
						errorMessage = "invalid v2 hierarchy counts at submesh " + std::to_string(i);
						return false;
					}
					if (!ValidateGeometryPages(pages, entry, previousEnd, bytes.size(), errorMessage))
					{
						errorMessage += " at submesh " + std::to_string(i);
						return false;
					}
					nextPage += entry.PageCount;
				}
				if (nextPage != hierarchy.PageCount || previousEnd != bytes.size())
				{
					errorMessage = "unclaimed v2 pages or trailing hierarchy data";
					return false;
				}
				return true;
			}

			bool ValidateHeader(std::span<const uint8_t> bytes, V2::NativeMeshHeader& header, std::string& errorMessage)
			{
				// Only fixed-width disk records with checked little-endian layouts are copied here.
				BoundedReader reader(bytes.data(), bytes.size());
				if (!reader.ReadValue(header) || header.Magic != Magic || header.Version != V2::FileVersion ||
					header.HeaderSize != sizeof(header) || header.Flags != 0 || header.FileSize < bytes.size() ||
					!IsNextSection(header.HeaderSize, header.BaseGeometryOffset) ||
					!IsValidRange(header.BaseGeometryOffset, header.BaseGeometrySize, bytes.size()))
				{
					errorMessage = "invalid v2 file header or truncated base geometry";
					return false;
				}

				if (UpdateChecksum(ChecksumSeed, bytes.data(), offsetof(V2::NativeMeshHeader, HeaderChecksum)) != header.HeaderChecksum)
				{
					errorMessage = "v2 header checksum mismatch";
					return false;
				}

				return true;
			}

			bool ValidateHierarchySection(std::span<const uint8_t> bytes, const V2::NativeMeshHeader& header,
										  std::span<const uint8_t> submeshBytes, V2::HierarchyHeader& hierarchy, std::string& errorMessage)
			{
				// A truncated hierarchy can leave the entire base intact. Integrity checks precede any recovery.
				if (!IsNextSection(header.BaseGeometryOffset + header.BaseGeometrySize, header.HierarchyOffset) ||
					!IsValidRange(header.HierarchyOffset, sizeof(V2::HierarchyHeader), header.FileSize))
				{
					errorMessage = "invalid v2 hierarchy offset or declared file size";
					return false;
				}
				if (header.FileSize != bytes.size())
				{
					errorMessage = "truncated v2 hierarchy after complete base geometry";
					return false;
				}
				if (!ValidateHierarchyLayout(bytes, header.HierarchyOffset, hierarchy, submeshBytes, errorMessage))
				{
					return false;
				}

				const auto section = bytes.subspan(header.HierarchyOffset);
				const auto payload = section.subspan(sizeof(hierarchy));
				const uint64_t seed = UpdateChecksum(ChecksumSeed, section.data(), offsetof(V2::HierarchyHeader, HierarchyChecksum));
				if (UpdateChecksum(seed, payload.data(), payload.size()) != hierarchy.HierarchyChecksum)
				{
					errorMessage = "v2 hierarchy checksum mismatch";
					return false;
				}
				return true;
			}

			constexpr uint64_t MaxCount = std::numeric_limits<uint32_t>::max();
			constexpr uint32_t PagesPerHierarchy = 5;

			// Only the directory is staged. Payloads go directly to the caller's temporary stream.
			struct V2WriteLayout
			{
				V2::NativeMeshHeader File;
				V2::BaseGeometryHeader Base;
				V2::HierarchyHeader Hierarchy;
				std::vector<V2::NativeHierarchyEntry> Entries;
				std::vector<V2::NativeGeometryPage> Pages;
			};

			uint64_t AlignmentPadding(uint64_t offset)
			{
				return (V2::SectionAlignment - offset % V2::SectionAlignment) % V2::SectionAlignment;
			}

			bool BuildWriteLayout(const ProcessedMeshGeometry& geometry, std::span<const MeshTriangleIndices> sourceTriangles,
								  V2WriteLayout& layout, std::string& errorMessage)
			{
				if (geometry.IsEmpty() || geometry.MeshletBounds.empty() || geometry.Indices.size() != sourceTriangles.size() ||
					geometry.ClusterHierarchies.size() != geometry.Submeshes.size() || geometry.Vertices.size() > MaxCount ||
					sourceTriangles.size() > MaxCount || geometry.Submeshes.size() > MaxCount || geometry.Materials.size() > MaxCount)
				{
					errorMessage = "invalid or oversized v2 geometry input";
					return false;
				}

				auto& base = layout.Base;
				base.VertexCount = static_cast<uint32_t>(geometry.Vertices.size());
				base.TriangleCount = static_cast<uint32_t>(sourceTriangles.size());
				base.SubmeshCount = static_cast<uint32_t>(geometry.Submeshes.size());
				base.MaterialSlotCount = static_cast<uint32_t>(geometry.Materials.size());
				layout.Entries.reserve(base.SubmeshCount);
				for (size_t i = 0; i < geometry.Submeshes.size(); ++i)
				{
					const Submesh& submesh = geometry.Submeshes[i];
					if (submesh.MaterialIndex != 0 && submesh.MaterialIndex >= base.MaterialSlotCount)
					{
						errorMessage = "invalid v2 material slot at submesh " + std::to_string(i);
						return false;
					}
					if (submesh.NodeName.size() > MaxCount - base.StringTableSize ||
						submesh.MeshName.size() > MaxCount - base.StringTableSize - submesh.NodeName.size())
					{
						errorMessage = "v2 submesh names exceed 32-bit string offsets";
						return false;
					}
					base.StringTableSize += submesh.NodeName.size() + submesh.MeshName.size();

					const ClusterHierarchy& data = geometry.ClusterHierarchies[i];
					V2::NativeHierarchyEntry& entry = layout.Entries.emplace_back();
					entry.FirstPage = static_cast<uint32_t>(layout.Pages.size());
					if (submesh.IndexCount == 0)
					{
						if (!data.Clusters.empty() || !data.Groups.empty() || !data.Nodes.empty() || data.RootCount != 0 ||
							!data.VertexReferences.empty() || !data.LocalTriangles.empty())
						{
							errorMessage = "unexpected v2 hierarchy for empty submesh " + std::to_string(i);
							return false;
						}
						continue;
					}

					if (data.RootCount == 0 || data.RootCount > data.Nodes.size() || data.LocalTriangles.size() % 3 != 0 ||
						data.Clusters.size() > MaxCount || data.Groups.size() > MaxCount || data.Nodes.size() > MaxCount ||
						data.VertexReferences.size() > MaxCount || data.LocalTriangles.size() > MaxCount ||
						layout.Pages.size() > MaxCount - PagesPerHierarchy)
					{
						errorMessage = "invalid or oversized v2 hierarchy at submesh " + std::to_string(i);
						return false;
					}

					entry.ClusterCount = static_cast<uint32_t>(data.Clusters.size());
					entry.GroupCount = static_cast<uint32_t>(data.Groups.size());
					entry.NodeCount = static_cast<uint32_t>(data.Nodes.size());
					entry.RootCount = data.RootCount;
					entry.VertexReferenceCount = static_cast<uint32_t>(data.VertexReferences.size());
					entry.LocalTriangleByteCount = static_cast<uint32_t>(data.LocalTriangles.size());

					const auto addPage = [&](V2::GeometryPageType type, uint32_t count, uint64_t stride)
					{
						layout.Pages.push_back({ 0, count * stride, type, 0, count });
					};
					addPage(V2::GeometryPageType::Clusters, entry.ClusterCount, sizeof(V2::NativeCluster));
					addPage(V2::GeometryPageType::Groups, entry.GroupCount, sizeof(V2::NativeClusterGroup));
					addPage(V2::GeometryPageType::Nodes, entry.NodeCount, sizeof(V2::NativeClusterBVHNode));
					addPage(V2::GeometryPageType::VertexReferences, entry.VertexReferenceCount, sizeof(uint32_t));
					addPage(V2::GeometryPageType::LocalTriangles, entry.LocalTriangleByteCount, sizeof(uint8_t));
					entry.PageCount = static_cast<uint32_t>(layout.Pages.size()) - entry.FirstPage;
				}

				base.GeometryHash = ComputeGeometryHash(geometry.Vertices, sourceTriangles, geometry.Submeshes);
				auto& file = layout.File;
				file.BaseGeometrySize = sizeof(base) + uint64_t(base.VertexCount) * sizeof(V2::NativeVertex) +
					uint64_t(base.TriangleCount) * sizeof(V2::NativeTriangle) +
					uint64_t(base.SubmeshCount) * sizeof(V2::NativeSubmesh) + base.StringTableSize;
				const uint64_t baseEnd = file.BaseGeometryOffset + file.BaseGeometrySize;
				file.HierarchyOffset = baseEnd + AlignmentPadding(baseEnd);

				auto& hierarchy = layout.Hierarchy;
				hierarchy.MeshoptimizerVersion = MESHOPTIMIZER_VERSION;
				hierarchy.HierarchyCount = base.SubmeshCount;
				hierarchy.SourceGeometryHash = base.GeometryHash;
				hierarchy.BuildSettingsHash = ComputeClusterBuildSettingsHash(ClusterHierarchyBuildSettings{});
				hierarchy.PageCount = static_cast<uint32_t>(layout.Pages.size());
				hierarchy.DirectorySize = layout.Entries.size() * sizeof(V2::NativeHierarchyEntry) +
					layout.Pages.size() * sizeof(V2::NativeGeometryPage);

				uint64_t offset = file.HierarchyOffset + sizeof(hierarchy) + hierarchy.DirectorySize;
				for (auto& page : layout.Pages)
				{
					const uint64_t padding = AlignmentPadding(offset);
					if (page.Size == 0 || !IsValidRange(offset, padding + page.Size, std::numeric_limits<std::streamoff>::max()))
					{
						errorMessage = "empty or oversized v2 hierarchy page";
						return false;
					}
					page.Offset = offset + padding;
					offset = page.Offset + page.Size;
				}
				file.FileSize = offset;
				hierarchy.HierarchySize = file.FileSize - file.HierarchyOffset;
				return true;
			}

			std::array<float, 3> PackVector(const glm::vec3& v)
			{
				return { v.x, v.y, v.z };
			}

			std::array<float, 4> PackSphere(const glm::vec4& sphere)
			{
				return { sphere.x, sphere.y, sphere.z, sphere.w };
			}

			void WriteBaseGeometry(ChecksummedWriter& writer, const ProcessedMeshGeometry& geometry,
								   std::span<const MeshTriangleIndices> sourceTriangles)
			{
				for (const MeshVertex& vertex : geometry.Vertices)
				{
					writer.WriteValue(V2::NativeVertex{ PackVector(vertex.Position), PackVector(vertex.Normal),
						PackVector(vertex.Tangent), PackVector(vertex.Binormal), { vertex.Texcoord.x, vertex.Texcoord.y } });
				}
				for (const MeshTriangleIndices& triangle : sourceTriangles)
				{
					writer.WriteValue(V2::NativeTriangle{ { triangle.Index0, triangle.Index1, triangle.Index2 } });
				}

				uint32_t stringOffset = 0;
				for (const Submesh& submesh : geometry.Submeshes)
				{
					V2::NativeSubmesh record;
					record.BaseVertex = submesh.BaseVertex;
					record.BaseIndex = submesh.BaseIndex;
					record.MaterialIndex = submesh.MaterialIndex;
					record.IndexCount = submesh.IndexCount;
					record.VertexCount = submesh.VertexCount;
					std::memcpy(record.Transform.data(), glm::value_ptr(submesh.Transform), sizeof(record.Transform));
					record.NodeNameOffset = stringOffset;
					record.NodeNameLength = static_cast<uint32_t>(submesh.NodeName.size());
					record.MeshNameOffset = stringOffset + record.NodeNameLength;
					record.MeshNameLength = static_cast<uint32_t>(submesh.MeshName.size());
					stringOffset = record.MeshNameOffset + record.MeshNameLength;
					writer.WriteValue(record);
				}
				for (const Submesh& submesh : geometry.Submeshes)
				{
					writer.WriteRaw(submesh.NodeName.data(), submesh.NodeName.size());
					writer.WriteRaw(submesh.MeshName.data(), submesh.MeshName.size());
				}
			}

			void WritePage(ChecksummedWriter& writer, const ClusterHierarchy& hierarchy, V2::GeometryPageType type)
			{
				switch (type)
				{
					case V2::GeometryPageType::Clusters:
						for (const Cluster& cluster : hierarchy.Clusters)
						{
							const auto& bounds = cluster.CullingBounds;
							const auto& range = cluster.LocalGeometryRange;
							writer.WriteValue(V2::NativeCluster{ cluster.GroupIndex, cluster.RefinedGroupIndex,
								PackSphere(bounds.BoundingSphere), PackVector(bounds.ConeAxis), bounds.ConeCutoff,
								range.VertexReferenceOffset, range.VertexCount, range.LocalTriangleByteOffset, cluster.TriangleCount });
						}
						break;
					case V2::GeometryPageType::Groups:
						for (const ClusterGroup& group : hierarchy.Groups)
						{
							writer.WriteValue(V2::NativeClusterGroup{ group.FirstCluster, group.ClusterCount, group.Level,
								PackSphere(group.SimplifiedBounds.BoundingSphere), group.SimplifiedBounds.GeometricError });
						}
						break;
					case V2::GeometryPageType::Nodes:
						for (const ClusterBVHNode& node : hierarchy.Nodes)
						{
							writer.WriteValue(V2::NativeClusterBVHNode{ PackSphere(node.Bounds.BoundingSphere),
								node.Bounds.GeometricError, node.GroupIndex, node.FirstChild, node.ChildCount });
						}
						break;
					case V2::GeometryPageType::VertexReferences:
						writer.WriteArray(hierarchy.VertexReferences);
						break;
					case V2::GeometryPageType::LocalTriangles:
						writer.WriteArray(hierarchy.LocalTriangles);
						break;
					default:
						break;
				}
			}

			bool DecodeBaseGeometry(std::span<const uint8_t> bytes, const V2::BaseGeometryHeader& base, ProcessedMeshGeometry& geometry)
			{
				const auto arrays = bytes.subspan(sizeof(base));
				BoundedReader reader(arrays.data(), arrays.size());
				geometry.Vertices.resize(base.VertexCount);
				for (MeshVertex& vertex : geometry.Vertices)
				{
					V2::NativeVertex record;
					if (!reader.ReadValue(record))
					{
						return false;
					}
					vertex.Position = glm::make_vec3(record.Position.data());
					vertex.Normal = glm::make_vec3(record.Normal.data());
					vertex.Tangent = glm::make_vec3(record.Tangent.data());
					vertex.Binormal = glm::make_vec3(record.Binormal.data());
					vertex.Texcoord = glm::make_vec2(record.Texcoord.data());
				}
				geometry.Indices.resize(base.TriangleCount);
				for (MeshTriangleIndices& triangle : geometry.Indices)
				{
					V2::NativeTriangle record;
					if (!reader.ReadValue(record))
					{
						return false;
					}
					triangle = { record.Indices[0], record.Indices[1], record.Indices[2] };
				}

				const auto* names = reinterpret_cast<const char*>(bytes.last(base.StringTableSize).data());
				geometry.Submeshes.resize(base.SubmeshCount);
				for (Submesh& submesh : geometry.Submeshes)
				{
					V2::NativeSubmesh record;
					if (!reader.ReadValue(record))
					{
						return false;
					}
					submesh.BaseVertex = record.BaseVertex;
					submesh.BaseIndex = record.BaseIndex;
					submesh.MaterialIndex = record.MaterialIndex;
					submesh.IndexCount = record.IndexCount;
					submesh.VertexCount = record.VertexCount;
					submesh.Transform = glm::make_mat4(record.Transform.data());
					submesh.NodeName.assign(names + record.NodeNameOffset, record.NodeNameLength);
					submesh.MeshName.assign(names + record.MeshNameOffset, record.MeshNameLength);
				}
				return ComputeGeometryHash(geometry.Vertices, geometry.Indices, geometry.Submeshes) == base.GeometryHash;
			}

			bool DecodePage(std::span<const uint8_t> bytes, const V2::NativeGeometryPage& page, ClusterHierarchy& hierarchy)
			{
				BoundedReader reader(bytes.data(), bytes.size());
				const size_t first = page.FirstElement;
				const size_t count = page.ElementCount;
				switch (page.Type)
				{
					case V2::GeometryPageType::Clusters:
						for (Cluster& cluster : std::span(hierarchy.Clusters).subspan(first, count))
						{
							V2::NativeCluster record;
							if (!reader.ReadValue(record))
							{
								return false;
							}
							cluster.GroupIndex = record.GroupIndex;
							cluster.RefinedGroupIndex = record.RefinedGroupIndex;
							cluster.CullingBounds.BoundingSphere = glm::make_vec4(record.BoundingSphere.data());
							cluster.CullingBounds.ConeAxis = glm::make_vec3(record.ConeAxis.data());
							cluster.CullingBounds.ConeCutoff = record.ConeCutoff;
							cluster.LocalGeometryRange = { record.VertexReferenceOffset, record.VertexCount, record.LocalTriangleByteOffset };
							cluster.TriangleCount = record.TriangleCount;
						}
						break;
					case V2::GeometryPageType::Groups:
						for (ClusterGroup& group : std::span(hierarchy.Groups).subspan(first, count))
						{
							V2::NativeClusterGroup record;
							if (!reader.ReadValue(record))
							{
								return false;
							}
							group.FirstCluster = record.FirstCluster;
							group.ClusterCount = record.ClusterCount;
							group.Level = record.Level;
							group.SimplifiedBounds = { glm::make_vec4(record.SimplifiedBoundingSphere.data()), record.SimplifiedGeometricError };
						}
						break;
					case V2::GeometryPageType::Nodes:
						for (ClusterBVHNode& node : std::span(hierarchy.Nodes).subspan(first, count))
						{
							V2::NativeClusterBVHNode record;
							if (!reader.ReadValue(record))
							{
								return false;
							}
							node.Bounds = { glm::make_vec4(record.BoundingSphere.data()), record.GeometricError };
							node.GroupIndex = record.GroupIndex;
							node.FirstChild = record.FirstChild;
							node.ChildCount = record.ChildCount;
						}
						break;
					case V2::GeometryPageType::VertexReferences:
						return reader.ReadRaw(hierarchy.VertexReferences.data() + first, count * sizeof(uint32_t));
					case V2::GeometryPageType::LocalTriangles:
						return reader.ReadRaw(hierarchy.LocalTriangles.data() + first, count);
					default:
						return false;
				}
				return reader.GetOffset() == bytes.size();
			}

			bool DecodeHierarchies(std::span<const uint8_t> bytes, uint64_t hierarchyOffset,
								   const V2::HierarchyHeader& header, ProcessedMeshGeometry& geometry)
			{
				const auto directory = bytes.subspan(hierarchyOffset + sizeof(header), header.DirectorySize);
				const size_t entryBytes = size_t(header.HierarchyCount) * sizeof(V2::NativeHierarchyEntry);
				BoundedReader entries(directory.data(), entryBytes);
				BoundedReader pages(directory.data() + entryBytes, directory.size() - entryBytes);
				geometry.ClusterHierarchies.resize(header.HierarchyCount);
				for (ClusterHierarchy& hierarchy : geometry.ClusterHierarchies)
				{
					V2::NativeHierarchyEntry entry;
					if (!entries.ReadValue(entry))
					{
						return false;
					}
					hierarchy.Clusters.resize(entry.ClusterCount);
					hierarchy.Groups.resize(entry.GroupCount);
					hierarchy.Nodes.resize(entry.NodeCount);
					hierarchy.RootCount = entry.RootCount;
					hierarchy.VertexReferences.resize(entry.VertexReferenceCount);
					hierarchy.LocalTriangles.resize(entry.LocalTriangleByteCount);
					for (uint32_t i = 0; i < entry.PageCount; ++i)
					{
						V2::NativeGeometryPage page;
						if (!pages.ReadValue(page) || !DecodePage(bytes.subspan(page.Offset, page.Size), page, hierarchy))
						{
							return false;
						}
					}
				}
				return true;
			}

			enum class CacheState
			{
				Hit,
				Legacy,
				Stale,
				DamagedHierarchy,
				DamagedBase,
				ChangedSource,
				Invalid,
				Unsupported
			};

			struct BaseGeometryView
			{
				std::span<const MeshVertex> Vertices;
				std::span<const MeshTriangleIndices> Triangles;
				std::span<const Submesh> Submeshes;
				size_t MaterialSlots;
			};

			template<typename T>
			bool SamePackedArray(std::span<const T> first, std::span<const T> second)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				return first.size() == second.size() && (first.empty() || std::memcmp(first.data(), second.data(), first.size_bytes()) == 0);
			}

			// GeometryHash deliberately omits shading attributes and metadata. Reimport must preserve those too.
			bool MatchesBase(const BaseGeometryView& expected, const ProcessedMeshGeometry& decoded, uint32_t materialSlots)
			{
				if (expected.MaterialSlots != materialSlots || expected.Submeshes.size() != decoded.Submeshes.size() ||
					expected.Vertices.size() != decoded.Vertices.size() ||
					!SamePackedArray<MeshTriangleIndices>(expected.Triangles, decoded.Indices))
				{
					return false;
				}

				for (size_t i = 0; i < expected.Vertices.size(); ++i)
				{
					const MeshVertex& a = expected.Vertices[i];
					const MeshVertex& b = decoded.Vertices[i];
					if (std::memcmp(glm::value_ptr(a.Position), glm::value_ptr(b.Position), 3 * sizeof(float)) != 0 ||
						std::memcmp(glm::value_ptr(a.Normal), glm::value_ptr(b.Normal), 3 * sizeof(float)) != 0 ||
						std::memcmp(glm::value_ptr(a.Tangent), glm::value_ptr(b.Tangent), 3 * sizeof(float)) != 0 ||
						std::memcmp(glm::value_ptr(a.Binormal), glm::value_ptr(b.Binormal), 3 * sizeof(float)) != 0 ||
						std::memcmp(glm::value_ptr(a.Texcoord), glm::value_ptr(b.Texcoord), 2 * sizeof(float)) != 0)
					{
						return false;
					}
				}
				for (size_t i = 0; i < expected.Submeshes.size(); ++i)
				{
					const Submesh& a = expected.Submeshes[i];
					const Submesh& b = decoded.Submeshes[i];
					if (a.BaseVertex != b.BaseVertex || a.BaseIndex != b.BaseIndex || a.IndexCount != b.IndexCount ||
						a.VertexCount != b.VertexCount || a.MaterialIndex != b.MaterialIndex || a.NodeName != b.NodeName ||
						a.MeshName != b.MeshName || std::memcmp(glm::value_ptr(a.Transform), glm::value_ptr(b.Transform), 16 * sizeof(float)) != 0)
					{
						return false;
					}
				}
				return true;
			}

			CacheState ReadV2(std::span<const uint8_t> bytes, const BaseGeometryView* expected,
							  ProcessedMeshGeometry& geometry, std::string& errorMessage)
			{
				V2::NativeMeshHeader file;
				V2::BaseGeometryHeader base;
				std::span<const uint8_t> submeshes;
				if (!ValidateHeader(bytes, file, errorMessage))
				{
					return CacheState::Invalid;
				}

				// An older editor must not replace a hierarchy whose schema it cannot interpret.
				if (IsValidRange(file.HierarchyOffset, sizeof(uint32_t), bytes.size()))
				{
					uint32_t version = 0;
					std::memcpy(&version, bytes.data() + file.HierarchyOffset, sizeof(version));
					if (version > V2::HierarchyVersion)
					{
						errorMessage = "newer hierarchy version " + std::to_string(version);
						return CacheState::Unsupported;
					}
				}

				const auto baseBytes = bytes.subspan(file.BaseGeometryOffset, file.BaseGeometrySize);
				if (UpdateChecksum(ChecksumSeed, baseBytes.data(), baseBytes.size()) != file.BaseChecksum)
				{
					errorMessage = "v2 base geometry checksum mismatch, reimport the original USD";
					return CacheState::DamagedBase;
				}
				if (!ValidateBaseGeometryLayout(baseBytes, base, submeshes, errorMessage))
				{
					return CacheState::DamagedBase;
				}
				if (!DecodeBaseGeometry(baseBytes, base, geometry))
				{
					errorMessage = "invalid v2 base geometry or geometry hash";
					return CacheState::DamagedBase;
				}
				if (expected && !MatchesBase(*expected, geometry, base.MaterialSlotCount))
				{
					errorMessage = "source geometry or metadata changed";
					return CacheState::ChangedSource;
				}
				geometry.Materials.resize(base.MaterialSlotCount);

				V2::HierarchyHeader hierarchy;
				if (!ValidateHierarchySection(bytes, file, submeshes, hierarchy, errorMessage))
				{
					return CacheState::DamagedHierarchy;
				}
				const ClusterHierarchyBuildSettings settings{};
				if (hierarchy.BuilderRevision != V2::BuilderVersion || hierarchy.MeshoptimizerVersion != MESHOPTIMIZER_VERSION ||
					hierarchy.BuildSettingsHash != ComputeClusterBuildSettingsHash(settings) || hierarchy.SourceGeometryHash != base.GeometryHash)
				{
					errorMessage = "hierarchy build or geometry identity changed";
					return CacheState::Stale;
				}

				if (!DecodeHierarchies(bytes, file.HierarchyOffset, hierarchy, geometry))
				{
					errorMessage = "failed to decode v2 hierarchy pages";
					return CacheState::DamagedHierarchy;
				}

				geometry = PrepareGeometryFromHierarchies(std::move(geometry), settings);
				if (geometry.IsEmpty())
				{
					// Extraction consumes its input. Recover only from the independently verified original bytes.
					if (!DecodeBaseGeometry(baseBytes, base, geometry))
					{
						errorMessage = "failed to recover original v2 triangles";
						return CacheState::Invalid;
					}
					geometry.Materials.resize(base.MaterialSlotCount);
					errorMessage = "invalid v2 cluster hierarchy or level-zero geometry";
					return CacheState::DamagedHierarchy;
				}
				return CacheState::Hit;
			}

			bool ReadSubmesh(BoundedReader& reader, Submesh& submesh)
			{
				return reader.ReadValue(submesh.BaseVertex) && reader.ReadValue(submesh.BaseIndex) &&
					reader.ReadValue(submesh.MaterialIndex) && reader.ReadValue(submesh.IndexCount) &&
					reader.ReadValue(submesh.VertexCount) && reader.ReadValue(submesh.MeshletOffset) &&
					reader.ReadValue(submesh.MeshletCount) && reader.ReadValue(submesh.Transform) &&
					reader.ReadString(submesh.NodeName) && reader.ReadString(submesh.MeshName);
			}

			bool ReadV1(std::span<const uint8_t> bytes, ProcessedMeshGeometry& geometry, std::string& errorMessage)
			{
				if (bytes.size() < sizeof(HeaderV1) + sizeof(uint64_t))
				{
					errorMessage = "native mesh v1 file is truncated";
					return false;
				}

				HeaderV1 header;
				std::memcpy(&header, bytes.data(), sizeof(header));

				const size_t payloadSize = bytes.size() - sizeof(HeaderV1) - sizeof(uint64_t);
				const uint8_t* payload = bytes.data() + sizeof(HeaderV1);
				uint64_t storedChecksum = 0;
				std::memcpy(&storedChecksum, payload + payloadSize, sizeof(storedChecksum));
				if (UpdateChecksum(ChecksumSeed, payload, payloadSize) != storedChecksum)
				{
					errorMessage = "checksum mismatch (corrupt or partially written)";
					return false;
				}

				BoundedReader reader(payload, payloadSize);
				bool valid = reader.ReadArray(geometry.Vertices, header.VertexCount) &&
					reader.ReadArray(geometry.Indices, header.TriangleCount);
				constexpr size_t MinSubmeshBytes = 9 * sizeof(uint32_t) + sizeof(glm::mat4);
				if (valid && uint64_t(header.SubmeshCount) * MinSubmeshBytes > payloadSize - reader.GetOffset())
				{
					valid = false;
				}
				if (valid)
				{
					geometry.Submeshes.resize(header.SubmeshCount);
					for (Submesh& submesh : geometry.Submeshes)
					{
						if (!ReadSubmesh(reader, submesh) ||
							(submesh.MaterialIndex != 0 && submesh.MaterialIndex >= header.MaterialSlotCount))
						{
							valid = false;
							break;
						}
					}
				}
				// Old meshlet tables may use different limits. Check their footprint and discard them.
				const uint64_t tableSize = uint64_t(header.MeshletBoundsCount) * sizeof(GPUMeshletBounds) +
					uint64_t(header.ClusterIndexRangeCount) * sizeof(ClusterIndexRange) +
					uint64_t(header.MeshletVertexReferenceCount) * sizeof(uint32_t) +
					uint64_t(header.MeshletLocalTriangleCount) + uint64_t(header.ClusterLocalGeometryRangeCount) * sizeof(ClusterLocalGeometryRange);
				if (!valid || header.Reserved != 0 || header.MaterialSlotCount > payloadSize ||
					header.MeshletBoundsCount != header.ClusterIndexRangeCount || header.MeshletBoundsCount != header.ClusterLocalGeometryRangeCount ||
					tableSize != payloadSize - reader.GetOffset())
				{
					errorMessage = "payload does not match its header";
					return false;
				}

				geometry.Materials.resize(header.MaterialSlotCount);
				return true;
			}

			CacheState ReadCache(const std::filesystem::path& absolutePath, const BaseGeometryView* expected,
								 ProcessedMeshGeometry& geometry, std::string& errorMessage)
			{
				std::ifstream stream(absolutePath, std::ios::binary | std::ios::ate);
				if (!stream)
				{
					errorMessage = "file not found or unreadable";
					return CacheState::Invalid;
				}

				const std::streamsize fileSize = stream.tellg();
				if (fileSize < static_cast<std::streamsize>(sizeof(FilePrefix)))
				{
					errorMessage = "file is truncated";
					return CacheState::Invalid;
				}
				std::vector<uint8_t> bytes(static_cast<size_t>(fileSize));
				stream.seekg(0);
				stream.read(reinterpret_cast<char*>(bytes.data()), fileSize);
				if (!stream)
				{
					errorMessage = "read failed";
					return CacheState::Invalid;
				}

				FilePrefix prefix;
				std::memcpy(&prefix, bytes.data(), sizeof(prefix));
				if (prefix.Magic != Magic)
				{
					errorMessage = "not a native mesh file";
					return CacheState::Invalid;
				}

				if (prefix.Version == VersionV1)
				{
					return ReadV1(bytes, geometry, errorMessage) ? CacheState::Legacy : CacheState::Invalid;
				}
				if (prefix.Version == V2::FileVersion)
				{
					return ReadV2(bytes, expected, geometry, errorMessage);
				}
				errorMessage = "unsupported native mesh version " + std::to_string(prefix.Version);
				return CacheState::Unsupported;
			}
		}

		bool IsNativeMeshPath(const std::filesystem::path& path)
		{
			return path.extension() == ".usdmesh";
		}

		bool WriteV2(std::ostream& stream, const ProcessedMeshGeometry& geometry,
					 std::span<const MeshTriangleIndices> sourceTriangles, std::string& errorMessage)
		{
			V2WriteLayout layout;
			if (!BuildWriteLayout(geometry, sourceTriangles, layout, errorMessage))
			{
				return false;
			}

			stream.seekp(0, std::ios::end);
			if (stream.tellp() != std::streampos(0))
			{
				errorMessage = "v2 output must be an empty seekable stream";
				return false;
			}

			auto& file = layout.File;
			auto& hierarchy = layout.Hierarchy;
			stream.write(reinterpret_cast<const char*>(&file), sizeof(file));
			ChecksummedWriter baseWriter(stream);
			baseWriter.WriteValue(layout.Base);
			WriteBaseGeometry(baseWriter, geometry, sourceTriangles);
			file.BaseChecksum = baseWriter.GetChecksum();

			// Section padding belongs to neither checksum. Page padding belongs to the hierarchy.
			constexpr std::array<uint8_t, V2::SectionAlignment> zeros{};
			const uint64_t baseEnd = file.BaseGeometryOffset + file.BaseGeometrySize;
			stream.write(reinterpret_cast<const char*>(zeros.data()), static_cast<std::streamsize>(AlignmentPadding(baseEnd)));
			stream.write(reinterpret_cast<const char*>(&hierarchy), sizeof(hierarchy));
			const uint64_t seed = UpdateChecksum(ChecksumSeed, &hierarchy, offsetof(V2::HierarchyHeader, HierarchyChecksum));
			ChecksummedWriter writer(stream, seed);
			writer.WriteArray(layout.Entries);
			writer.WriteArray(layout.Pages);
			uint64_t offset = file.HierarchyOffset + sizeof(hierarchy) + hierarchy.DirectorySize;
			for (size_t i = 0; i < layout.Entries.size(); ++i)
			{
				const auto& entry = layout.Entries[i];
				for (uint32_t j = 0; j < entry.PageCount; ++j)
				{
					const auto& page = layout.Pages[entry.FirstPage + j];
					writer.WriteRaw(zeros.data(), page.Offset - offset);
					WritePage(writer, geometry.ClusterHierarchies[i], page.Type);
					offset = page.Offset + page.Size;
				}
			}
			const std::streampos expectedEnd(static_cast<std::streamoff>(file.FileSize));
			if (!stream || stream.tellp() != expectedEnd)
			{
				errorMessage = "failed to write complete v2 payload";
				return false;
			}

			hierarchy.HierarchyChecksum = writer.GetChecksum();
			file.HeaderChecksum = UpdateChecksum(ChecksumSeed, &file, offsetof(V2::NativeMeshHeader, HeaderChecksum));
			stream.seekp(static_cast<std::streamoff>(file.HierarchyOffset));
			stream.write(reinterpret_cast<const char*>(&hierarchy), sizeof(hierarchy));
			stream.seekp(0);
			stream.write(reinterpret_cast<const char*>(&file), sizeof(file));
			stream.seekp(0, std::ios::end);
			stream.flush();
			if (!stream || stream.tellp() != expectedEnd)
			{
				errorMessage = "failed to finalize v2 headers";
				return false;
			}
			return true;
		}

		namespace
		{
			bool MatchesRuntimeGeometry(const ProcessedMeshGeometry& built, const ProcessedMeshGeometry& loaded)
			{
				if (!SamePackedArray<MeshTriangleIndices>(built.Indices, loaded.Indices) ||
					!SamePackedArray<GPUMeshletBounds>(built.MeshletBounds, loaded.MeshletBounds) ||
					!SamePackedArray<ClusterIndexRange>(built.ClusterIndexRanges, loaded.ClusterIndexRanges) ||
					!SamePackedArray<ClusterLocalGeometryRange>(built.ClusterLocalGeometryRanges, loaded.ClusterLocalGeometryRanges) ||
					!SamePackedArray<uint32_t>(built.MeshletVertexReferences, loaded.MeshletVertexReferences) ||
					!SamePackedArray<uint8_t>(built.MeshletLocalTriangles, loaded.MeshletLocalTriangles) ||
					built.ClusterHierarchies.size() != loaded.ClusterHierarchies.size())
				{
					return false;
				}

				for (size_t i = 0; i < built.Submeshes.size(); ++i)
				{
					if (built.Submeshes[i].MeshletOffset != loaded.Submeshes[i].MeshletOffset ||
						built.Submeshes[i].MeshletCount != loaded.Submeshes[i].MeshletCount ||
						ComputeClusterHierarchyHash(built.ClusterHierarchies[i]) != ComputeClusterHierarchyHash(loaded.ClusterHierarchies[i]))
					{
						return false;
					}
				}
				return true;
			}

			bool StoreVerified(const std::filesystem::path& path, const ProcessedMeshGeometry& built,
							   std::span<const MeshTriangleIndices> triangles, std::string& errorMessage)
			{
				std::error_code error;
				const auto directory = path.parent_path();
				if (!directory.empty())
				{
					std::filesystem::create_directories(directory, error);
					if (error)
					{
						errorMessage = "cannot create native mesh directory: " + error.message();
						return false;
					}
				}

				const auto temporaryPath = directory / ("cmsh-" + std::to_string(static_cast<uint64_t>(UUID{})) + ".tmp");
				std::ofstream stream(temporaryPath, std::ios::binary | std::ios::trunc);
				if (!stream)
				{
					errorMessage = "cannot open temporary native mesh file";
					return false;
				}
				const bool written = WriteV2(stream, built, triangles, errorMessage);
				stream.close();
				bool verified = false;
				if (written && stream)
				{
					// Use the strict decoder directly. Verification must never trigger migration or repair.
					const BaseGeometryView expected{ built.Vertices, triangles, built.Submeshes, built.Materials.size() };
					ProcessedMeshGeometry loaded;
					verified = ReadCache(temporaryPath, &expected, loaded, errorMessage) == CacheState::Hit &&
						MatchesRuntimeGeometry(built, loaded);
					if (!verified && errorMessage.empty())
					{
						errorMessage = "v2 round-trip geometry mismatch";
					}
				}
				else if (written)
				{
					errorMessage = "failed to close temporary native mesh file";
				}

				if (verified)
				{
					// Same-directory replacement must succeed in one operation. Never unlink the previous asset.
					std::filesystem::rename(temporaryPath, path, error);
					if (!error)
					{
						return true;
					}
					errorMessage = "native mesh replacement failed: " + error.message();
				}
				std::filesystem::remove(temporaryPath, error);
				return false;
			}

			bool BuildAndStore(const std::filesystem::path& path, ImportedMeshGeometry&& imported,
							   std::vector<Ref<MaterialAsset>>&& materials, ProcessedMeshGeometry& geometry, std::string& errorMessage)
			{
				errorMessage.clear();
				std::vector<MeshTriangleIndices> sourceTriangles;
				auto built = BuildProcessedGeometry(std::move(imported), std::move(materials), &sourceTriangles);
				if (built.IsEmpty())
				{
					errorMessage = "cannot build cluster hierarchies from base geometry";
					return false;
				}
				if (!StoreVerified(path, built, sourceTriangles, errorMessage))
				{
					return false;
				}
				geometry = std::move(built);
				return true;
			}
		}

		bool Import(const std::filesystem::path& absolutePath, ImportedMeshGeometry&& imported,
					std::vector<Ref<MaterialAsset>>&& materials, ProcessedMeshGeometry& geometry, std::string& errorMessage)
		{
			std::error_code error;
			if (std::filesystem::exists(absolutePath, error))
			{
				const BaseGeometryView expected{ imported.Vertices, imported.Indices, imported.Submeshes, materials.size() };
				ProcessedMeshGeometry cached;
				const CacheState state = ReadCache(absolutePath, &expected, cached, errorMessage);
				if (state == CacheState::Hit)
				{
					cached.Materials = std::move(materials);
					geometry = std::move(cached);
					NV_CORE_INFO("[NativeMesh] HIT reimport '{}'", absolutePath.string());
					return true;
				}
				if (state == CacheState::Unsupported || state == CacheState::Invalid)
				{
					return false;
				}
				NV_CORE_INFO("[NativeMesh] Reimport '{}': {}", absolutePath.string(),
							 state == CacheState::Legacy ? "legacy v1" : errorMessage);
			}
			if (error)
			{
				errorMessage = "cannot inspect native mesh destination: " + error.message();
				return false;
			}
			if (!BuildAndStore(absolutePath, std::move(imported), std::move(materials), geometry, errorMessage))
			{
				return false;
			}
			NV_CORE_INFO("[NativeMesh] STORED v2 '{}' (round trip verified)", absolutePath.string());
			return true;
		}

		bool Read(const std::filesystem::path& absolutePath, ProcessedMeshGeometry& geometry, std::string& errorMessage)
		{
			ProcessedMeshGeometry cached;
			const CacheState state = ReadCache(absolutePath, nullptr, cached, errorMessage);
			if (state == CacheState::Hit)
			{
				geometry = std::move(cached);
				NV_CORE_INFO("[NativeMesh] HIT v2 '{}'", absolutePath.string());
				return true;
			}
			if (state != CacheState::Legacy && state != CacheState::Stale && state != CacheState::DamagedHierarchy)
			{
				return false;
			}

			// V1 only retained reordered triangles. They become the canonical input for this migration.
			ImportedMeshGeometry imported;
			imported.Vertices = std::move(cached.Vertices);
			imported.Indices = std::move(cached.Indices);
			imported.Submeshes = std::move(cached.Submeshes);
			const std::string reason = state == CacheState::Legacy ? "legacy v1" : errorMessage;
			cached.ClusterHierarchies.clear();
			if (!BuildAndStore(absolutePath, std::move(imported), std::move(cached.Materials), geometry, errorMessage))
			{
				return false;
			}
			NV_CORE_INFO("[NativeMesh] {} '{}' ({}; round trip verified)",
						 state == CacheState::Legacy ? "MIGRATED" : "REBUILT", absolutePath.string(), reason);
			return true;
		}
	}
}
