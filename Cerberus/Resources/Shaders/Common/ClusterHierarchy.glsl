#ifndef CERBERUS_COMMON_CLUSTER_HIERARCHY_GLSL
#define CERBERUS_COMMON_CLUSTER_HIERARCHY_GLSL

// std430 array layouts matching Renderer/Scene/ClusterHierarchyGPU.h.
struct GPUClusterLink
{
    uint GroupIndex;
    int RefinedGroupIndex;
};

struct GPUClusterGroup
{
    vec4 BoundingSphere;
    float GeometricError;
    uint FirstCluster;
    uint ClusterCount;
    uint Level;
};

struct GPUClusterBVHNode
{
    vec4 BoundingSphere;
    float GeometricError;
    int GroupIndex;
    uint FirstChild;
    uint ChildCount;
};

struct GPUClusterHierarchy
{
    uint ClusterOffset;
    uint ClusterCount;
    uint GroupOffset;
    uint GroupCount;
    uint NodeOffset;
    uint NodeCount;
    uint RootCount;
    uint LevelZeroClusterCount;
};

#endif // CERBERUS_COMMON_CLUSTER_HIERARCHY_GLSL
