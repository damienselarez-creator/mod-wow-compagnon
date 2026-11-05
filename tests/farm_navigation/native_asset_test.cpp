#include "CompanionFarmTravelPolicy.h"
#include "DetourAlloc.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshQuery.h"
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>

struct Point
{
    float x = 0, y = 0, z = 0;
};
struct TileHeader
{
    uint32_t magic, detourVersion, version, size;
    std::array<unsigned char, 40> remaining;
};
static_assert(sizeof(TileHeader) == 56); // Current core MmapTileHeader public file format.

void Require(bool condition, char const* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

int main(int argc, char** argv)
{
    try
    {
        Require(argc == 3, "Expected navigation data and a saved-point scenario");
        std::filesystem::path data(argv[1]);
        std::ifstream scenario(argv[2]);
        uint32_t map = 0;
        Point source;
        Require(bool(scenario >> map >> source.x >> source.y >> source.z), "Invalid source point");
        std::vector<Point> targets;
        for (Point point; scenario >> point.x >> point.y >> point.z;)
            targets.push_back(point);
        Require(!targets.empty(), "No native resource targets");
        std::ostringstream prefix;
        prefix << std::setw(3) << std::setfill('0') << map;
        std::ifstream mapFile(data / (prefix.str() + ".mmap"), std::ios::binary);
        dtNavMeshParams params;
        Require(bool(mapFile.read(reinterpret_cast<char*>(&params), sizeof(params))), "Unreadable mmap parameters");
        std::unique_ptr<dtNavMesh, decltype(&dtFreeNavMesh)> mesh(dtAllocNavMesh(), dtFreeNavMesh);
        Require(mesh && dtStatusSucceed(mesh->init(&params)), "Navigation mesh initialization failed");
        float minX = source.y, maxX = source.y, minY = source.x, maxY = source.x;
        for (auto const& point : targets)
        {
            minX = std::min(minX, point.y);
            maxX = std::max(maxX, point.y);
            minY = std::min(minY, point.x);
            maxY = std::max(maxY, point.x);
        }
        constexpr float border = 1067;
        uint32_t loaded = 0;
        for (auto const& file : std::filesystem::directory_iterator(data))
        {
            if (file.path().extension() != ".mmtile" || file.path().filename().string().rfind(prefix.str(), 0))
                continue;
            std::ifstream tile(file.path(), std::ios::binary);
            TileHeader header;
            dtMeshHeader geometry;
            Require(bool(tile.read(reinterpret_cast<char*>(&header), sizeof(header))), "Unreadable tile header");
            Require(header.magic == 0x4d4d4150 && header.version == 20 &&
                header.detourVersion == DT_NAVMESH_VERSION, "Unexpected native tile format");
            Require(bool(tile.read(reinterpret_cast<char*>(&geometry), sizeof(geometry))), "Unreadable tile geometry");
            if (geometry.bmax[0] < minX - border || geometry.bmin[0] > maxX + border ||
                geometry.bmax[2] < minY - border || geometry.bmin[2] > maxY + border)
                continue;
            auto* bytes = static_cast<unsigned char*>(dtAlloc(header.size, DT_ALLOC_PERM));
            Require(bytes, "Tile allocation failed");
            tile.seekg(sizeof(header));
            if (!tile.read(reinterpret_cast<char*>(bytes), header.size) ||
                dtStatusFailed(mesh->addTile(bytes, int(header.size), DT_TILE_FREE_DATA, 0, nullptr)))
            {
                dtFree(bytes);
                throw std::runtime_error("Native tile load failed");
            }
            ++loaded;
        }
        std::unique_ptr<dtNavMeshQuery, decltype(&dtFreeNavMeshQuery)> query(dtAllocNavMeshQuery(), dtFreeNavMeshQuery);
        Require(query && dtStatusSucceed(query->init(mesh.get(), 32768)), "Query initialization failed");
        dtQueryFilter filter;
        filter.setIncludeFlags(1); // Terrestrial ground only; no air shortcuts.
        filter.setExcludeFlags(0);
        auto nearest = [&](Point const& point, dtPolyRef& poly, float* position)
        {
            float native[3] = {point.y, point.z, point.x};
            float bounds[3] = {3, 5, 3};
            query->findNearestPoly(native, bounds, &filter, &poly, position);
            if (!poly)
            {
                bounds[1] = 200;
                query->findNearestPoly(native, bounds, &filter, &poly, position);
            }
            return bool(poly);
        };
        dtPolyRef startRef = 0;
        float start[3];
        Require(nearest(source, startRef, start), "Saved source point has no nearby ground polygon");
        uint32_t connected = 0, partial = 0, steps = 0, longPaths = 0;
        float longest = 0, maximumStep = 0;
        for (auto const& target : targets)
        {
            dtPolyRef endRef = 0;
            float end[3];
            if (!nearest(target, endRef, end))
                continue;
            dtPolyRef corridor[74];
            int count = 0;
            if (dtStatusFailed(query->findPath(startRef, endRef, start, end, &filter, corridor, &count, 74)) || !count)
                continue;
            bool complete = corridor[count - 1] == endRef;
            if (!complete)
                query->closestPointOnPoly(corridor[count - 1], end, end, nullptr);
            float corners[74 * 3];
            int cornerCount = 0;
            auto status = query->findStraightPath(start, end, corridor, count, corners, nullptr, nullptr,
                &cornerCount, 74);
            if (dtStatusFailed(status) || (status & DT_BUFFER_TOO_SMALL) || cornerCount < 2)
                continue;
            std::vector<Point> points;
            float length = 0;
            for (int index = 0; index < cornerCount; ++index)
            {
                Point point{corners[index * 3 + 2], corners[index * 3], corners[index * 3 + 1]};
                if (!points.empty())
                    length += std::hypot(std::hypot(point.x - points.back().x, point.y - points.back().y),
                        point.z - points.back().z);
                points.push_back(point);
            }
            Point next;
            Require(CompanionFarm::NextRouteStep(points, 70, next), "No production walking segment");
            float distance = std::hypot(std::hypot(next.x - points.front().x, next.y - points.front().y),
                next.z - points.front().z);
            Require(distance <= 70.01f, "Walking segment exceeds its native path budget");
            dtPolyRef stepRef = 0;
            float snapped[3];
            Require(nearest(next, stepRef, snapped), "Walking segment leaves the native ground mesh");
            maximumStep = std::max(maximumStep, distance);
            longest = std::max(longest, length);
            ++steps;
            if (complete)
                ++connected;
            else
                ++partial;
            if (length > 296)
                ++longPaths;
        }
        Require(loaded && steps >= 5 && connected && longPaths, "Insufficient native long-path coverage");
        std::cout << "{\"state\":\"PASS\",\"offline_only\":true,\"map\":" << map
            << ",\"tiles\":" << loaded << ",\"targets\":" << targets.size()
            << ",\"verified_steps\":" << steps << ",\"connected\":" << connected
            << ",\"partial\":" << partial << ",\"long_paths_over_296\":" << longPaths
            << ",\"longest_corner_route\":" << longest << ",\"maximum_first_step\":" << maximumStep << "}\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << "Offline navigation check failed: " << error.what() << '\n';
        return 1;
    }
}
