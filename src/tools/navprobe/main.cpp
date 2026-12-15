/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "IVMapMgr.h"
#include "NavData.h"
#include "NavQuery.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace navprobe;

namespace
{
    char const* USAGE =
        "navprobe - offline navmesh and height probe\n"
        "\n"
        "  navprobe --map ID [--data DIR] [--gameobject SPEC]... <command> [flags]\n"
        "\n"
        "Commands:\n"
        "  coverage                       navmesh params, tile counts, .map and vmap presence\n"
        "  point X Y Z                    on-mesh test, snapped Z, full height breakdown\n"
        "  path X1 Y1 Z1 X2 Y2 Z2         PathType mask, poly count, waypoints, length\n"
        "  ring X Y Z RADIUS HEADINGS     pass/fail table around a centre\n"
        "  los X1 Y1 Z1 X2 Y2 Z2          line of sight between two points\n"
        "  los                            same, reading 6-tuples from stdin, one verdict per line\n"
        "\n"
        "Gameobjects (repeatable):\n"
        "  --gameobject ID,X,Y,Z,O[,S]    place the collision model of display ID at X Y Z with\n"
        "                                 orientation O and scale S (default 1). point, ring and\n"
        "                                 los read it for floor and sight the way Map does; path\n"
        "                                 only for its waypoint Z\n"
        "\n"
        "Profile flags (default: ground player):\n"
        "  --creature                     use the creature branch of CreateFilter\n"
        "  --can-fly                      CanFly: shortcuts out of mesh holes and far-from-poly\n"
        "  --no-swim                      clear CanSwim\n"
        "  --falling                      IsFalling: allows a downhill shortcut\n"
        "  --hover H                      hover height added by UpdateAllowedPositionZ\n"
        "  --collision H                  collision height (default 2.03128)\n"
        "  --nav MASK                     override the filter include flags, e.g. 0x01\n"
        "\n"
        "Ring flags:\n"
        "  --los-from X Y Z               also report whether each slot can see this point\n"
        "\n"
        "Path flags:\n"
        "  --straight                     findStraightPath instead of the smooth path\n"
        "  --limit D                      SetPathLengthLimit in yards\n"
        "\n"
        "Output:\n"
        "  --format table|json            default table\n"
        "\n"
        "Every tile on disk is preloaded, so answers are \"reachable in principle\". The server only\n"
        "holds tiles for grids it has loaded, so an in-game .mmap query can legitimately differ.\n"
        "Corridor reuse, raycast mode, the slope gate and liquid are not modelled - see README.md.\n"
        "Gameobject collision is live server state, so only --gameobject models carry a floor or\n"
        "block sight here, each treated as spawned and ready (a door closed): a door or a\n"
        "destructible that blocks in game and is not placed does not block here.\n";

    bool ParseFloat(char const* s, float& out)
    {
        char* end = nullptr;
        out = std::strtof(s, &end);
        return end && *end == '\0';
    }

    bool ParseGameObject(std::string const& spec, GameObjectPlacement& out)
    {
        std::vector<std::string> fields;
        std::size_t start = 0;
        while (true)
        {
            std::size_t const comma = spec.find(',', start);
            fields.push_back(spec.substr(start, comma - start));
            if (comma == std::string::npos)
                break;

            start = comma + 1;
        }

        if (fields.size() != 5 && fields.size() != 6)
            return false;

        auto const isDigit = [](unsigned char c) { return std::isdigit(c) != 0; };
        if (fields[0].empty() || !std::all_of(fields[0].begin(), fields[0].end(), isDigit))
            return false;

        out.displayId = uint32(std::strtoul(fields[0].c_str(), nullptr, 10));

        float* const values[] = { &out.x, &out.y, &out.z, &out.orientation, &out.scale };
        for (std::size_t i = 1; i < fields.size(); ++i)
            if (fields[i].empty() || !ParseFloat(fields[i].c_str(), *values[i - 1]))
                return false;

        return out.scale > 0.0f;
    }

    char const* HeightText(float h, char* buf, std::size_t size, char const* absent = "none")
    {
        if (h <= INVALID_HEIGHT)
            snprintf(buf, size, "%s", absent);
        else
            snprintf(buf, size, "%.3f", h);

        return buf;
    }

    struct Options
    {
        std::string dataDir = "/azerothcore/env/dist/data";
        uint32 mapId = 0;
        bool haveMap = false;
        bool json = false;
        bool straight = false;
        float limit = 0.0f;
        UnitProfile profile;
        std::string command;
        std::vector<float> coords;
        // ring --los-from: the point every generated slot has to be able to see.
        bool haveLosFrom = false;
        float losFrom[3] = { 0.0f, 0.0f, 0.0f };
        std::vector<GameObjectPlacement> gameObjects;
    };

    void PrintGameObjects(HeightData const& height, bool json)
    {
        std::vector<PlacedGameObject> const& placed = height.GameObjects();
        if (placed.empty())
            return;

        if (json)
            printf("  \"gameObjects\": [\n");

        for (std::size_t i = 0; i < placed.size(); ++i)
        {
            GameObjectPlacement const& p = placed[i].placement;
            G3D::AABox const& bounds = placed[i].model->GetBounds();
            if (json)
            {
                printf("    { \"displayId\": %u, \"model\": \"%s\", \"x\": %.3f, \"y\": %.3f, \"z\": %.3f, "
                       "\"o\": %.3f, \"scale\": %.3f, \"boundsLow\": [%.3f, %.3f, %.3f], "
                       "\"boundsHigh\": [%.3f, %.3f, %.3f] }%s\n",
                       p.displayId, placed[i].model->name.c_str(), p.x, p.y, p.z, p.orientation, p.scale,
                       bounds.low().x, bounds.low().y, bounds.low().z,
                       bounds.high().x, bounds.high().y, bounds.high().z, i + 1 < placed.size() ? "," : "");
                continue;
            }

            printf("gameobject   %u  %s\n", p.displayId, placed[i].model->name.c_str());
            printf("             at (%.3f, %.3f, %.3f)  o %.3f  scale %.2f\n", p.x, p.y, p.z, p.orientation, p.scale);
            printf("             bounds (%.1f, %.1f, %.1f) .. (%.1f, %.1f, %.1f)\n",
                   bounds.low().x, bounds.low().y, bounds.low().z, bounds.high().x, bounds.high().y, bounds.high().z);
        }

        if (json)
            printf("  ],\n");
    }

    void PrintHeightBreakdown(HeightData const& height, UnitProfile const& profile, float x, float y, float z,
                              bool json)
    {
        char b1[32], b2[32], b3[32], b4[32];
        bool const placed = !height.GameObjects().empty();
        float const probeZ = z + std::max(profile.collisionHeight, Z_OFFSET_FIND_HEIGHT);
        float const gridZ = height.GetGridHeight(x, y);
        float const vmapZ = height.GetVmapHeight(x, y, probeZ);
        float const gameObjectZ = height.GetGameObjectHeight(x, y, probeZ);
        float const mapZ = height.GetMapHeightForUnit(profile, x, y, z);
        float groundZ = INVALID_HEIGHT;
        float const settled = height.UpdateAllowedPositionZ(profile, x, y, z, &groundZ);

        if (json)
        {
            printf("  \"terrainZ\": %s,\n", HeightText(gridZ, b1, sizeof(b1), "null"));
            printf("  \"vmapZ\": %s,\n", HeightText(vmapZ, b2, sizeof(b2), "null"));
            if (placed)
                printf("  \"gameObjectZ\": %s,\n", HeightText(gameObjectZ, b4, sizeof(b4), "null"));

            printf("  \"mapHeight\": %s,\n", HeightText(mapZ, b3, sizeof(b3), "null"));
            printf("  \"updateAllowedPositionZ\": %.3f,\n", settled);
            printf("  \"zDelta\": %.3f,\n", settled - z);
            return;
        }

        printf("  terrain (.map)          %s\n", HeightText(gridZ, b1, sizeof(b1)));
        printf("  vmap (WMO/M2)           %s\n", HeightText(vmapZ, b2, sizeof(b2)));
        if (placed)
            printf("  gameobject (placed)     %s\n", HeightText(gameObjectZ, b4, sizeof(b4)));

        printf("  Map::GetHeight          %s\n", HeightText(mapZ, b3, sizeof(b3)));
        printf("  UpdateAllowedPositionZ  %.3f  (dz %+.3f)\n", settled, settled - z);

        if (std::fabs(settled - z) > 1.0f)
            printf("  ** Z would be rewritten by %.1f yards **\n", settled - z);
    }
}

int main(int argc, char** argv)
{
    Options opt;

    for (int i = 1; i < argc; ++i)
    {
        std::string const arg = argv[i];
        auto next = [&](char const* what) -> char const*
        {
            if (i + 1 >= argc)
            {
                printf("error: %s needs a value\n", what);
                std::exit(1);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h")
        {
            printf("%s", USAGE);
            return 0;
        }
        else if (arg == "--data")
            opt.dataDir = next("--data");
        else if (arg == "--map")
        {
            opt.mapId = uint32(std::atoi(next("--map")));
            opt.haveMap = true;
        }
        else if (arg == "--format")
            opt.json = std::string(next("--format")) == "json";
        else if (arg == "--creature")
            opt.profile.isCreature = true;
        else if (arg == "--can-fly")
            opt.profile.canFly = true;
        else if (arg == "--no-swim")
            opt.profile.canSwim = false;
        else if (arg == "--falling")
            opt.profile.isFalling = true;
        else if (arg == "--hover")
            ParseFloat(next("--hover"), opt.profile.hoverHeight);
        else if (arg == "--collision")
            ParseFloat(next("--collision"), opt.profile.collisionHeight);
        else if (arg == "--nav")
            opt.profile.navFlagsOverride = uint16(std::strtoul(next("--nav"), nullptr, 0));
        else if (arg == "--straight")
            opt.straight = true;
        else if (arg == "--limit")
            ParseFloat(next("--limit"), opt.limit);
        else if (arg == "--los-from")
        {
            for (float& component : opt.losFrom)
            {
                if (!ParseFloat(next("--los-from"), component))
                {
                    printf("error: --los-from needs three numbers\n");
                    return 1;
                }
            }
            opt.haveLosFrom = true;
        }
        else if (arg == "--gameobject")
        {
            GameObjectPlacement placement;
            char const* spec = next("--gameobject");
            if (!ParseGameObject(spec, placement))
            {
                printf("error: --gameobject %s: expected DISPLAYID,X,Y,Z,O[,SCALE] with a positive scale\n", spec);
                return 1;
            }
            opt.gameObjects.push_back(placement);
        }
        else if (arg == "--slope-check")
            printf("note: --slope-check is not ported (it needs liquid data); ignoring\n");
        else if (arg.rfind("--", 0) == 0)
        {
            printf("error: unknown flag %s\n", arg.c_str());
            return 1;
        }
        else if (opt.command.empty())
            opt.command = arg;
        else
        {
            float value;
            if (!ParseFloat(arg.c_str(), value))
            {
                printf("error: %s is not a number\n", arg.c_str());
                return 1;
            }
            opt.coords.push_back(value);
        }
    }

    if (opt.command.empty() || !opt.haveMap)
    {
        printf("%s", USAGE);
        return 1;
    }

    NavMesh mesh;
    std::string error;
    bool const meshLoaded = mesh.Load(opt.dataDir, opt.mapId, error);

    HeightData height;
    height.Load(opt.dataDir, opt.mapId);

    std::string placeError;
    if (!opt.gameObjects.empty() && !height.PlaceGameObjects(opt.gameObjects, placeError))
    {
        printf("error: --gameobject: %s\n", placeError.c_str());
        return 2;
    }

    // `los` reads vmaps only, so a map with no navmesh generated still answers it.
    if (!meshLoaded && opt.command != "coverage" && opt.command != "los")
    {
        printf("error: %s\n", error.c_str());
        return 2;
    }

    if (opt.command == "coverage")
    {
        if (opt.json)
        {
            printf("{\n");
            printf("  \"map\": %u,\n", opt.mapId);
            PrintGameObjects(height, true);
            printf("  \"navmesh\": %s,\n", meshLoaded ? "true" : "false");
            printf("  \"maxTiles\": %d,\n", mesh.HasParams() ? mesh.Params().maxTiles : 0);
            printf("  \"tileFiles\": %u,\n", mesh.TileFilesFound());
            printf("  \"tilesLoaded\": %u,\n", mesh.TilesLoaded());
            printf("  \"mapFiles\": %u,\n", height.GridFilesFound());
            printf("  \"vmapTileFiles\": %u,\n", height.VmapFilesFound());
            printf("  \"vmapTree\": %s,\n", height.HasVmapTree() ? "true" : "false");
            printf("  \"vmapTilesLoaded\": %u\n", height.VmapTilesLoaded());
            printf("}\n");
            return 0;
        }

        printf("map %03u  data %s\n\n", opt.mapId, opt.dataDir.c_str());

        if (!meshLoaded)
            printf("navmesh      NOT LOADED: %s\n", error.c_str());
        else
        {
            dtNavMeshParams const& p = mesh.Params();
            printf("params       orig (%g, %g, %g)  tile %.4f x %.4f\n", p.orig[0], p.orig[1], p.orig[2],
                   p.tileWidth, p.tileHeight);
            // maxPolys is 1 << DT_POLY_BITS, which overflows the int Detour stores it in.
            printf("             maxTiles %d  maxPolys %u\n", p.maxTiles, uint32(p.maxPolys));
            printf("mmtiles      %u on disk, %u loaded\n", mesh.TileFilesFound(), mesh.TilesLoaded());
        }

        if (meshLoaded && mesh.TilesLoaded() == 0)
            printf("             ** no navmesh tiles: every path here short-circuits to a shortcut\n"
                   "                and reports PATHFIND_NORMAL|PATHFIND_NOT_USING_PATH (0x11) **\n");

        if (!mesh.TileCoords().empty())
        {
            int minX = 1 << 30, maxX = -1, minY = 1 << 30, maxY = -1;
            for (auto const& tile : mesh.TileCoords())
            {
                minX = std::min(minX, tile.first);
                maxX = std::max(maxX, tile.first);
                minY = std::min(minY, tile.second);
                maxY = std::max(maxY, tile.second);
            }
            printf("             tile span x [%d..%d]  y [%d..%d]\n", minX, maxX, minY, maxY);
        }

        printf("maps         %u .map grid tiles\n", height.GridFilesFound());
        // A grid with no .vmtile still registers as loaded - the tree tracks empty tiles too.
        printf("vmaps        %u .vmtile on disk, tree %s, %u grid tiles registered\n",
               height.VmapFilesFound(), height.HasVmapTree() ? "present" : "MISSING",
               height.VmapTilesLoaded());

        if (!height.HasVmapTree() && height.GameObjects().empty())
            printf("             ** no vmap tree: WMO/M2 collision is unavailable, so ground height\n"
                   "                comes from the raw .map surface alone, and `los` has nothing to\n"
                   "                block with - every ray reads as clear **\n");
        else if (!height.HasVmapTree())
            printf("             ** no vmap tree: WMO/M2 collision is unavailable, so ground height\n"
                   "                comes from the raw .map surface and the placed gameobjects alone,\n"
                   "                and only those gameobjects block `los` **\n");

        PrintGameObjects(height, false);

        for (std::string const& warning : mesh.Warnings())
            printf("warning      %s\n", warning.c_str());

        return 0;
    }

    if (opt.command == "point")
    {
        if (opt.coords.size() != 3)
        {
            printf("error: point needs X Y Z\n");
            return 1;
        }

        G3D::Vector3 const p(opt.coords[0], opt.coords[1], opt.coords[2]);
        NavQuery query(mesh, height, opt.profile);

        float point[VERTEX_SIZE] = { p.y, p.z, p.x };
        float closest[VERTEX_SIZE] = { 0.0f, 0.0f, 0.0f };
        float dist = 0.0f;
        bool const haveTile = query.HaveTile(p);
        dtPolyRef const poly = haveTile ? query.GetPolyByLocation(point, &dist, closest) : INVALID_POLYREF;

        int gx, gy;
        ComputeGridCoord(p.x, p.y, gx, gy);

        if (opt.json)
        {
            printf("{\n");
            printf("  \"map\": %u,\n", opt.mapId);
            PrintGameObjects(height, true);
            printf("  \"x\": %.3f, \"y\": %.3f, \"z\": %.3f,\n", p.x, p.y, p.z);
            printf("  \"grid\": [%d, %d],\n", gx, gy);
            printf("  \"haveTile\": %s,\n", haveTile ? "true" : "false");
            printf("  \"onMesh\": %s,\n", poly != INVALID_POLYREF ? "true" : "false");
            printf("  \"polyRef\": %llu,\n", (unsigned long long)poly);
            if (poly != INVALID_POLYREF)
            {
                printf("  \"distToPoly\": %.3f,\n", dist);
                printf("  \"meshZ\": %.3f,\n", closest[1]);
            }
            PrintHeightBreakdown(height, opt.profile, p.x, p.y, p.z, true);
            printf("  \"profile\": \"%s\"\n", opt.profile.Describe().c_str());
            printf("}\n");
            return 0;
        }

        printf("map %03u  point (%.3f, %.3f, %.3f)  grid [%d,%d]\n", opt.mapId, p.x, p.y, p.z, gx, gy);
        printf("profile      %s\n", opt.profile.Describe().c_str());
        PrintGameObjects(height, false);
        printf("\nnavmesh\n");
        printf("  tile loaded           %s\n", haveTile ? "yes" : "NO");
        if (!haveTile)
            printf("  -> CalculatePath short-circuits to BuildShortcut here\n");
        else if (poly == INVALID_POLYREF)
            printf("  nearest poly          NONE within {3,50,3} - OFF MESH\n");
        else
        {
            printf("  nearest poly          0x%llx\n", (unsigned long long)poly);
            printf("  distance to poly      %.3f%s\n", dist, dist > 7.0f ? "  (> 7.0, FARFROMPOLY)" : "");
            printf("  mesh surface Z        %.3f  (dz %+.3f)\n", closest[1], closest[1] - p.z);
        }

        printf("\nheight\n");
        PrintHeightBreakdown(height, opt.profile, p.x, p.y, p.z, false);

        if (!height.HasVmapTree() && height.GameObjects().empty())
            printf("  (no vmaps on this map - terrain is the only surface)\n");

        printf("\nliquid is not modelled offline, and the only gameobject collision is what --gameobject placed.\n");
        return 0;
    }

    if (opt.command == "path")
    {
        if (opt.coords.size() != 6)
        {
            printf("error: path needs X1 Y1 Z1 X2 Y2 Z2\n");
            return 1;
        }

        G3D::Vector3 const start(opt.coords[0], opt.coords[1], opt.coords[2]);
        G3D::Vector3 const end(opt.coords[3], opt.coords[4], opt.coords[5]);

        NavQuery query(mesh, height, opt.profile);
        query.SetUseStraightPath(opt.straight);
        if (opt.limit > 0.0f)
            query.SetPathLengthLimit(opt.limit);

        if (!query.CalculatePath(start, end))
        {
            printf("error: coordinates are outside the map\n");
            return 1;
        }

        uint32 const type = query.GetPathType();
        char const* gameObjectNote = "placed gameobjects add no navmesh polygons: the path is the navmesh's "
                                     "alone, and only its waypoint Z, set by UpdateAllowedPositionZ as "
                                     "NormalizePath does, stands on them";

        if (opt.json)
        {
            printf("{\n");
            printf("  \"map\": %u,\n", opt.mapId);
            PrintGameObjects(height, true);
            if (!height.GameObjects().empty())
                printf("  \"gameObjectNote\": \"%s\",\n", gameObjectNote);

            printf("  \"type\": %u,\n", type);
            printf("  \"typeHex\": \"0x%02x\",\n", type);
            printf("  \"typeNames\": \"%s\",\n", DescribePathType(type).c_str());
            printf("  \"polyLength\": %u,\n", query.GetPolyLength());
            printf("  \"points\": %zu,\n", query.GetPath().size());
            printf("  \"length\": %.3f,\n", query.GetPathLength());
            printf("  \"distToStartPoly\": %.3f,\n", query.GetDistToStartPoly());
            printf("  \"distToEndPoly\": %.3f,\n", query.GetDistToEndPoly());
            printf("  \"actualEnd\": [%.3f, %.3f, %.3f],\n", query.GetActualEndPosition().x,
                   query.GetActualEndPosition().y, query.GetActualEndPosition().z);
            printf("  \"waypoints\": [\n");
            for (std::size_t i = 0; i < query.GetPath().size(); ++i)
            {
                G3D::Vector3 const& v = query.GetPath()[i];
                printf("    [%.3f, %.3f, %.3f]%s\n", v.x, v.y, v.z,
                       i + 1 < query.GetPath().size() ? "," : "");
            }
            printf("  ]\n}\n");
            return 0;
        }

        printf("map %03u  %s\n", opt.mapId, opt.straight ? "findStraightPath" : "smooth path");
        printf("profile      %s\n", opt.profile.Describe().c_str());
        PrintGameObjects(height, false);
        printf("\nfrom         (%.3f, %.3f, %.3f)\n", start.x, start.y, start.z);
        printf("to           (%.3f, %.3f, %.3f)\n", end.x, end.y, end.z);
        printf("actual end   (%.3f, %.3f, %.3f)\n\n", query.GetActualEndPosition().x,
               query.GetActualEndPosition().y, query.GetActualEndPosition().z);

        printf("TYPE         0x%02x  %s\n", type, DescribePathType(type).c_str());
        printf("polys        %u from findPath\n", query.GetFindPathPolys());
        printf("points       %zu\n", query.GetPath().size());
        printf("length       %.2f yards\n", query.GetPathLength());
        printf("start poly   %.3f away%s\n", query.GetDistToStartPoly(),
               query.GetDistToStartPoly() > 7.0f ? "  (FARFROMPOLY)" : "");
        printf("end poly     %.3f away%s\n", query.GetDistToEndPoly(),
               query.GetDistToEndPoly() > 7.0f ? "  (FARFROMPOLY)" : "");

        if (!query.GetNote().empty())
            printf("\nnote: %s\n", query.GetNote().c_str());

        if (!height.GameObjects().empty())
            printf("\nnote: %s\n", gameObjectNote);

        if (type & PATHFIND_NOT_USING_PATH)
            printf("\n0x10 is set: this is a straight line, not a navmesh path. Read the type as a\n"
                   "mask - 0x%02x equals neither PATHFIND_NORMAL nor PATHFIND_INCOMPLETE.\n", type);

        printf("\nwaypoints\n");
        for (std::size_t i = 0; i < query.GetPath().size(); ++i)
        {
            G3D::Vector3 const& v = query.GetPath()[i];
            printf("  %3zu  %10.3f %10.3f %10.3f\n", i, v.x, v.y, v.z);
        }

        return 0;
    }

    if (opt.command == "ring")
    {
        if (opt.coords.size() != 5)
        {
            printf("error: ring needs X Y Z RADIUS HEADINGS\n");
            return 1;
        }

        float const cx = opt.coords[0];
        float const cy = opt.coords[1];
        float const cz = opt.coords[2];
        float const radius = opt.coords[3];
        int const headings = int(opt.coords[4]);

        if (headings <= 0)
        {
            printf("error: HEADINGS must be positive\n");
            return 1;
        }

        NavQuery query(mesh, height, opt.profile);
        int onMesh = 0;
        int inSight = 0;

        if (opt.json)
        {
            printf("{\n  \"map\": %u,\n", opt.mapId);
            PrintGameObjects(height, true);
            printf("  \"points\": [\n");
        }
        else
        {
            printf("map %03u  ring around (%.3f, %.3f, %.3f)  radius %.2f  %d headings\n",
                   opt.mapId, cx, cy, cz, radius, headings);
            printf("profile      %s\n", opt.profile.Describe().c_str());
            if (opt.haveLosFrom)
                printf("sight from   (%.3f, %.3f, %.3f)\n", opt.losFrom[0], opt.losFrom[1], opt.losFrom[2]);

            PrintGameObjects(height, false);
            printf("\n  deg          x          y          z   tile   poly    dist    meshZ   settledZ%s\n",
                   opt.haveLosFrom ? "   sight" : "");
        }

        for (int i = 0; i < headings; ++i)
        {
            float const angle = float(2.0 * M_PI * i / headings);
            float const x = cx + radius * std::cos(angle);
            float const y = cy + radius * std::sin(angle);
            G3D::Vector3 const p(x, y, cz);

            float point[VERTEX_SIZE] = { p.y, p.z, p.x };
            float closest[VERTEX_SIZE] = { 0.0f, 0.0f, 0.0f };
            float dist = 0.0f;
            bool const haveTile = query.HaveTile(p);
            dtPolyRef const poly = haveTile ? query.GetPolyByLocation(point, &dist, closest) : INVALID_POLYREF;
            float const settled = height.UpdateAllowedPositionZ(opt.profile, x, y, cz);

            if (poly != INVALID_POLYREF)
                ++onMesh;

            // Cast from where the bot would actually stand, which is the settled Z rather than the
            // ring's nominal one - a slot half a yard below the floor sees through it.
            bool clear = true;
            if (opt.haveLosFrom)
            {
                float const eye = opt.profile.collisionHeight;
                clear = height.IsInLineOfSight(x, y, settled + eye, opt.losFrom[0], opt.losFrom[1],
                                               opt.losFrom[2] + eye);
                if (clear)
                    ++inSight;
            }

            if (opt.json)
            {
                printf("    { \"deg\": %.1f, \"x\": %.3f, \"y\": %.3f, \"z\": %.3f, \"tile\": %s, "
                       "\"onMesh\": %s, \"distToPoly\": %.3f, \"settledZ\": %.3f",
                       angle * 180.0f / float(M_PI), x, y, cz, haveTile ? "true" : "false",
                       poly != INVALID_POLYREF ? "true" : "false", dist, settled);
                if (opt.haveLosFrom)
                    printf(", \"inLineOfSight\": %s", clear ? "true" : "false");
                printf(" }%s\n", i + 1 < headings ? "," : "");
                continue;
            }

            char distText[16] = "       -";
            char meshText[16] = "       -";
            if (poly != INVALID_POLYREF)
            {
                snprintf(distText, sizeof(distText), "%8.2f", dist);
                snprintf(meshText, sizeof(meshText), "%8.3f", closest[1]);
            }

            printf("%5.0f %10.3f %10.3f %10.3f %6s %6s %s %s %10.3f%s\n",
                   angle * 180.0f / float(M_PI), x, y, cz,
                   haveTile ? "yes" : "NO",
                   poly != INVALID_POLYREF ? "yes" : "OFF",
                   distText, meshText, settled,
                   opt.haveLosFrom ? (clear ? "     yes" : "   BLIND") : "");
        }

        if (opt.json)
        {
            printf("  ],\n  \"onMesh\": %d,\n  \"total\": %d", onMesh, headings);
            if (opt.haveLosFrom)
                printf(",\n  \"inLineOfSight\": %d", inSight);
            printf("\n}\n");
        }
        else
        {
            printf("\n%d/%d on mesh", onMesh, headings);
            if (opt.haveLosFrom)
                printf(", %d/%d in sight", inSight, headings);
            printf("\n");
            if (opt.haveLosFrom && !height.HasVmapTree() && height.GameObjects().empty())
                printf("warning: no vmap tree loaded - nothing can block, so every slot reads as sighted\n");
        }

        return 0;
    }

    if (opt.command == "los")
    {
        float const eyeHeight = opt.profile.collisionHeight;

        // No coordinates means a sweep on stdin, one "X1 Y1 Z1 X2 Y2 Z2" per line. Loading the vmap
        // tree is the expensive part and it is per-process, so a thousand rays asked one invocation
        // at a time costs a thousand tree loads - which is the difference between this answering a
        // question offline and nobody using it.
        if (opt.coords.empty())
        {
            uint32 total = 0;
            uint32 clearCount = 0;
            float a[3], b[3];
            while (scanf("%f %f %f %f %f %f", &a[0], &a[1], &a[2], &b[0], &b[1], &b[2]) == 6)
            {
                bool const ok = height.IsInLineOfSight(a[0], a[1], a[2] + eyeHeight,
                                                       b[0], b[1], b[2] + eyeHeight);
                ++total;
                clearCount += ok ? 1 : 0;
                printf("%s\n", ok ? "CLEAR" : "BLOCKED");
            }

            fprintf(stderr, "%u/%u clear\n", clearCount, total);
            if (!height.HasVmapTree() && height.GameObjects().empty())
                fprintf(stderr, "warning: no vmap tree loaded - nothing can block\n");
            return 0;
        }

        if (opt.coords.size() != 6)
        {
            printf("error: los needs X1 Y1 Z1 X2 Y2 Z2, or no coordinates to read them from stdin\n");
            return 1;
        }

        // WorldObject::IsWithinLOSInMap casts from the observer's eye, not its feet, so the collision
        // height goes on both ends. Without it a ray along the floor clips every doorstep.
        float const eye = eyeHeight;
        bool const clear = height.IsInLineOfSight(opt.coords[0], opt.coords[1], opt.coords[2] + eye,
                                                  opt.coords[3], opt.coords[4], opt.coords[5] + eye);

        if (opt.json)
        {
            printf("{\n  \"map\": %u,\n", opt.mapId);
            PrintGameObjects(height, true);
            printf("  \"from\": [%.3f, %.3f, %.3f],\n  \"to\": [%.3f, %.3f, %.3f],\n"
                   "  \"eye\": %.5f,\n  \"vmapTree\": %s,\n  \"inLineOfSight\": %s\n}\n",
                   opt.coords[0], opt.coords[1], opt.coords[2],
                   opt.coords[3], opt.coords[4], opt.coords[5], eye,
                   height.HasVmapTree() ? "true" : "false", clear ? "true" : "false");
            return 0;
        }

        printf("map %03u  line of sight\n", opt.mapId);
        PrintGameObjects(height, false);
        printf("from       (%.3f, %.3f, %.3f) + %.5f eye\n", opt.coords[0], opt.coords[1], opt.coords[2], eye);
        printf("to         (%.3f, %.3f, %.3f) + %.5f eye\n", opt.coords[3], opt.coords[4], opt.coords[5], eye);
        printf("sight      %s\n", clear ? "CLEAR" : "BLOCKED");
        if (!height.HasVmapTree() && height.GameObjects().empty())
            printf("warning: no vmap tree loaded - nothing can block, so CLEAR here means nothing\n");

        printf("note: static WMO and M2, plus the --gameobject models; other gameobjects are live server state\n");
        return 0;
    }

    printf("error: unknown command %s\n\n%s", opt.command.c_str(), USAGE);
    return 1;
}
