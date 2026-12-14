#pragma once
#include "Asset/Asset.h"
#include "Math/Matrix.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <vector>

namespace cerberus
{
	// Local-to-parent TRS stored as a contiguous binary record.
	struct InstanceTransform
	{
		glm::vec3 Position{ 0.0f };
		glm::quat Rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
		glm::vec3 Scale{ 1.0f };

		glm::mat4 ToMatrix() const
		{
			return math::MatFactory::CreateTransformMatrix(Position, Rotation, Scale);
		}
	};
	static_assert(std::is_trivially_copyable_v<InstanceTransform>, "InstanceTransform is read/written as a flat binary array");

	// Static placements sharing a Mesh asset; multiple batches may reference the same Mesh.
	class InstanceBatchAsset : public Asset
	{
	public:
		InstanceBatchAsset() = default;
		InstanceBatchAsset(AssetHandle meshHandle, std::vector<InstanceTransform> transforms)
			: m_MeshHandle(meshHandle), m_Transforms(std::move(transforms))
		{
		}

		AssetHandle GetMeshHandle() const { return m_MeshHandle; }
		void SetMeshHandle(AssetHandle handle) { m_MeshHandle = handle; }

		const std::vector<InstanceTransform>& GetTransforms() const { return m_Transforms; }
		std::vector<InstanceTransform>& GetTransforms() { return m_Transforms; }
		void SetTransforms(std::vector<InstanceTransform> transforms) { m_Transforms = std::move(transforms); }

		uint32_t GetInstanceCount() const { return static_cast<uint32_t>(m_Transforms.size()); }

		static AssetType GetStaticType() { return AssetType::InstanceBatch; }
		virtual AssetType GetAssetType() const override { return GetStaticType(); }

	private:
		AssetHandle m_MeshHandle = 0;
		std::vector<InstanceTransform> m_Transforms;
	};
}
