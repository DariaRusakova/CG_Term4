#pragma once
#include <cstdint>
#include <vector>
#include <stdexcept>
#include <unordered_map>

struct Meshlet { uint32_t vertexOffset, vertexCount, triangleOffset, triangleCount; };
struct MeshletData {
    std::vector<Meshlet> meshlets;
    std::vector<uint32_t> vertices;
    std::vector<uint32_t> triangles; // Three 8-bit local indices in a uint32.
};

inline MeshletData BuildMeshlets(const std::vector<uint32_t>& indices, size_t vertexCount) {
    if (indices.size() % 3) throw std::runtime_error("Mesh indices are not triangles");
    MeshletData result;
    std::unordered_map<uint32_t, uint32_t> local;
    Meshlet current{0, 0, 0, 0};
    auto flush = [&]() {
        if (!current.triangleCount) return;
        result.meshlets.push_back(current);
        current = {uint32_t(result.vertices.size()), 0, uint32_t(result.triangles.size()), 0};
        local.clear();
    };
    for (size_t i = 0; i < indices.size(); i += 3) {
        uint32_t extra = 0;
        for (int j = 0; j < 3; ++j) {
            if (indices[i+j] >= vertexCount) throw std::runtime_error("Mesh index out of range");
            bool duplicate = false;
            for (int k = 0; k < j; ++k) duplicate |= indices[i+k] == indices[i+j];
            if (!duplicate && !local.count(indices[i+j])) ++extra;
        }
        if (current.triangleCount == 126 || current.vertexCount + extra > 64) flush();
        uint32_t packed = 0;
        for (int j = 0; j < 3; ++j) {
            auto it = local.find(indices[i+j]);
            if (it == local.end()) {
                uint32_t n = current.vertexCount++;
                result.vertices.push_back(indices[i+j]);
                it = local.emplace(indices[i+j], n).first;
            }
            packed |= it->second << (8*j);
        }
        result.triangles.push_back(packed);
        ++current.triangleCount;
    }
    flush();
    // Reconstruct the original ordered index stream, including degenerate triangles.
    size_t offset = 0;
    for (const auto& m : result.meshlets) {
        for (uint32_t t = 0; t < m.triangleCount; ++t) {
            uint32_t p = result.triangles[m.triangleOffset+t];
            for (int j = 0; j < 3; ++j) {
                uint32_t l = (p >> (8*j)) & 255;
                if (l >= m.vertexCount || result.vertices[m.vertexOffset+l] != indices[offset++])
                    throw std::runtime_error("Meshlet validation failed");
            }
        }
    }
    if (offset != indices.size()) throw std::runtime_error("Meshlet triangle count mismatch");
    return result;
}
