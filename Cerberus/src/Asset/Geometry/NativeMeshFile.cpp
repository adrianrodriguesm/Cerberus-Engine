#include "pch.h"
#include "NativeMeshFile.h"

#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <type_traits>

namespace cerberus
{
	namespace NativeMeshFile
	{
		namespace
		{
			static_assert(std::is_trivially_copyable_v<MeshVertex>);
			static_assert(std::is_trivially_copyable_v<MeshTriangleIndices>);
			static_assert(std::is_trivially_copyable_v<GPUMeshletBounds>);
			static_assert(std::is_trivially_copyable_v<MeshletRange>);
			static_assert(std::is_trivially_copyable_v<MeshletLocalRange>);

			struct Header
			{
				uint32_t Magic = NativeMeshFile::Magic;
				uint32_t Version = NativeMeshFile::Version;
				uint32_t VertexCount = 0;
				uint32_t TriangleCount = 0;
				uint32_t SubmeshCount = 0;
				uint32_t MeshletBoundsCount = 0;
				uint32_t MeshletRangeCount = 0;
				uint32_t MeshletVertexReferenceCount = 0;
				uint32_t MeshletLocalTriangleCount = 0;
				uint32_t MeshletLocalRangeCount = 0;
				uint32_t MaterialSlotCount = 0;
				uint32_t Reserved = 0;
			};

			// Everything after the header is covered by this checksum, stored as the final 8 bytes.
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
				explicit ChecksummedWriter(std::ofstream& stream) : m_Stream(stream) {}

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
				void WriteString(const std::string& text)
				{
					WriteValue(static_cast<uint32_t>(text.size()));
					WriteRaw(text.data(), text.size());
				}
				uint64_t GetChecksum() const { return m_Checksum; }

			private:
				std::ofstream& m_Stream;
				uint64_t m_Checksum = ChecksumSeed;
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

			// Submesh holds std::string members, so it is stored field by field.
			void WriteSubmesh(ChecksummedWriter& writer, const Submesh& submesh)
			{
				writer.WriteValue(submesh.BaseVertex);
				writer.WriteValue(submesh.BaseIndex);
				writer.WriteValue(submesh.MaterialIndex);
				writer.WriteValue(submesh.IndexCount);
				writer.WriteValue(submesh.VertexCount);
				writer.WriteValue(submesh.MeshletOffset);
				writer.WriteValue(submesh.MeshletCount);
				writer.WriteValue(submesh.Transform);
				writer.WriteString(submesh.NodeName);
				writer.WriteString(submesh.MeshName);
			}

			bool ReadSubmesh(BoundedReader& reader, Submesh& submesh)
			{
				return reader.ReadValue(submesh.BaseVertex) && reader.ReadValue(submesh.BaseIndex) &&
					reader.ReadValue(submesh.MaterialIndex) && reader.ReadValue(submesh.IndexCount) &&
					reader.ReadValue(submesh.VertexCount) && reader.ReadValue(submesh.MeshletOffset) &&
					reader.ReadValue(submesh.MeshletCount) && reader.ReadValue(submesh.Transform) &&
					reader.ReadString(submesh.NodeName) && reader.ReadString(submesh.MeshName);
			}
		}

		bool IsNativeMeshPath(const std::filesystem::path& path)
		{
			return path.extension() == ".usdmesh";
		}

		bool Write(const std::filesystem::path& absolutePath, const MeshSource& meshSource)
		{
			std::error_code error;
			std::filesystem::create_directories(absolutePath.parent_path(), error);
			const std::filesystem::path temporaryPath = absolutePath.string() + ".tmp";

			{
				std::ofstream stream(temporaryPath, std::ios::binary | std::ios::trunc);
				if (!stream)
				{
					return false;
				}

				Header header;
				header.VertexCount = static_cast<uint32_t>(meshSource.GetVertices().size());
				header.TriangleCount = static_cast<uint32_t>(meshSource.GetIndices().size());
				header.SubmeshCount = static_cast<uint32_t>(meshSource.GetSubmeshes().size());
				header.MeshletBoundsCount = static_cast<uint32_t>(meshSource.GetMeshlets().size());
				header.MeshletRangeCount = static_cast<uint32_t>(meshSource.GetMeshletRanges().size());
				header.MeshletVertexReferenceCount = static_cast<uint32_t>(meshSource.GetMeshletVertexReferences().size());
				header.MeshletLocalTriangleCount = static_cast<uint32_t>(meshSource.GetMeshletLocalTriangles().size());
				header.MeshletLocalRangeCount = static_cast<uint32_t>(meshSource.GetMeshletLocalRanges().size());
				header.MaterialSlotCount = meshSource.GetMaterialSlotCount();
				stream.write(reinterpret_cast<const char*>(&header), sizeof(header));

				ChecksummedWriter writer(stream);
				writer.WriteArray(meshSource.GetVertices());
				writer.WriteArray(meshSource.GetIndices());
				for (const Submesh& submesh : meshSource.GetSubmeshes())
				{
					WriteSubmesh(writer, submesh);
				}
				writer.WriteArray(meshSource.GetMeshlets());
				writer.WriteArray(meshSource.GetMeshletRanges());
				writer.WriteArray(meshSource.GetMeshletVertexReferences());
				writer.WriteArray(meshSource.GetMeshletLocalTriangles());
				writer.WriteArray(meshSource.GetMeshletLocalRanges());

				const uint64_t checksum = writer.GetChecksum();
				stream.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
				stream.flush();
				if (!stream)
				{
					stream.close();
					std::filesystem::remove(temporaryPath, error);
					return false;
				}
			}

			std::filesystem::rename(temporaryPath, absolutePath, error);
			if (error)
			{
				std::filesystem::remove(absolutePath, error);
				error.clear();
				std::filesystem::rename(temporaryPath, absolutePath, error);
			}
			return !error;
		}

		bool Read(const std::filesystem::path& absolutePath, ProcessedMeshGeometry& geometry, std::string& errorMessage)
		{
			std::ifstream stream(absolutePath, std::ios::binary | std::ios::ate);
			if (!stream)
			{
				errorMessage = "file not found or unreadable";
				return false;
			}

			const std::streamsize fileSize = stream.tellg();
			if (fileSize < static_cast<std::streamsize>(sizeof(Header) + sizeof(uint64_t)))
			{
				errorMessage = "file is truncated";
				return false;
			}
			std::vector<uint8_t> bytes(static_cast<size_t>(fileSize));
			stream.seekg(0);
			stream.read(reinterpret_cast<char*>(bytes.data()), fileSize);
			if (!stream)
			{
				errorMessage = "read failed";
				return false;
			}

			Header header;
			std::memcpy(&header, bytes.data(), sizeof(header));
			if (header.Magic != Magic)
			{
				errorMessage = "not a native mesh file";
				return false;
			}
			if (header.Version != Version)
			{
				errorMessage = "unsupported version " + std::to_string(header.Version);
				return false;
			}

			const size_t payloadSize = bytes.size() - sizeof(Header) - sizeof(uint64_t);
			const uint8_t* payload = bytes.data() + sizeof(Header);
			uint64_t storedChecksum = 0;
			std::memcpy(&storedChecksum, payload + payloadSize, sizeof(storedChecksum));
			if (UpdateChecksum(ChecksumSeed, payload, payloadSize) != storedChecksum)
			{
				errorMessage = "checksum mismatch (corrupt or partially written)";
				return false;
			}

			BoundedReader reader(payload, payloadSize);
			geometry = ProcessedMeshGeometry{};
			bool valid = reader.ReadArray(geometry.Vertices, header.VertexCount) &&
				reader.ReadArray(geometry.Indices, header.TriangleCount);
			if (valid && static_cast<uint64_t>(header.SubmeshCount) * 64 > payloadSize)
			{
				valid = false;
			}
			if (valid)
			{
				geometry.Submeshes.resize(header.SubmeshCount);
				for (Submesh& submesh : geometry.Submeshes)
				{
					if (!ReadSubmesh(reader, submesh))
					{
						valid = false;
						break;
					}
				}
			}
			valid = valid && reader.ReadArray(geometry.MeshletBounds, header.MeshletBoundsCount) &&
				reader.ReadArray(geometry.MeshletRanges, header.MeshletRangeCount) &&
				reader.ReadArray(geometry.MeshletVertexReferences, header.MeshletVertexReferenceCount) &&
				reader.ReadArray(geometry.MeshletLocalTriangles, header.MeshletLocalTriangleCount) &&
				reader.ReadArray(geometry.MeshletLocalRanges, header.MeshletLocalRangeCount);
			if (!valid || reader.GetOffset() != payloadSize)
			{
				errorMessage = "payload does not match its header";
				return false;
			}

			geometry.Materials.resize(header.MaterialSlotCount);
			return true;
		}
	}
}
