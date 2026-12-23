#include "leak_cleaner.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "darkorbit.h"
#include "memory.h"
#include "offsets.h"

// the order of the per-minute line: 3D (ships and their effects, then models, materials and
// render lists), then UI, then the rest
const LeakCleaner::Stats LeakCleaner::DEFAULT_STATS[PART_COUNT] = {
    { "ships",     "released", "dead ships kept by their HUD's lock listener, 2D damage counts and hover listeners, ship views on shared animations, ended warning views, scatter laser listeners, locator gear views" },
    { "markers",   "disposed", "out of range markers (2D: their views), empty marker containers, heat seeking rocket markers" },
    { "particles", "disposed", "particle clones: repair robot sparks, engine and speed buff effects, old lock markers; endless EMP effects (given an end)" },
    { "cannons",   "released", "cannon shot effects (made one-shot)" },
    { "meshes",    "disposed", "pooled meshes and cached laser, rocket and marker meshes the game dropped, unused debug axes" },
    { "models",    "released", "disposed 3D models and textures from their use counters" },
    { "materials", "disposed", "prototype materials of freed managers" },
    { "lights",    "released", "disposed materials and dropped particle templates from the light picker" },
    { "zones",     "disposed", "zone tiles and their materials" },
    { "renders",   "cleared",  "stale render list entries (removed 3D objects)" },
    { "tooltips",  "removed",  "tooltips of objects off the stage" },
    { "countdowns", "stopped", "countdowns of dropped assembly recipes and boosters, replaced countdown intervals, removed timer icons" },
    { "lists",     "cleared",  "stale UI registry entries (renamed components of discarded windows)" },
    { "news",      "rebuilt",  "command center news lists (dropped the duplicates)" },
    { "features",  "removed",  "what every revive adds again: space search listeners of the features menu, battle pass quests, reward pictures and their slide shows" },
    { "logs",      "released", "old gate builder log lines, duplicate log window mediators (their window listeners), skipped Kronos text updates" },
    { "tweens",    "unlinked", "finished tweens, looping timelines of disposed 2D map assets and map background views" },
    { "downloads", "cleared",  "download try counters and lazy loader entries after successful downloads, disposed downloads in the unload list" },
    { "sounds",    "released", "finished sound channels from the game's list of playing sounds" },
};

static inline bool is_object_atom(Atom a) { return (a & 7) == 1 && (a & ~Atom(7)) != 0; }
static constexpr Atom NULL_ATOM = 1;  // kObjectType without a pointer
static constexpr Atom int_atom(int32_t v) { return (Atom(intptr_t(v)) << 3) | 6; }  // kIntptrType

static inline avm::ScriptObject *as_object(Atom a)
{
    return is_object_atom(a) ? reinterpret_cast<avm::ScriptObject *>(avm::remove_kind(a)) : nullptr;
}

static inline avm::ScriptObject *this_object(uintptr_t *argv)
{
    return avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[0]));
}

// vtable index of a method a class declares: found in the declaring class' own vtable (base
// of this one), subclasses keep the index (an override takes the same slot). 0: none.
static uint32_t declared_method_index(avm::VTable *vtable, const GameLayout::Binding &method)
{
    for (int depth = 0; vtable && depth < 32; vtable = vtable->base, depth++)
    {
        if (vtable->traits != method.owner)
            continue;
        auto methods = vtable->get_methods();
        for (uint32_t i = 0; i < methods.size(); i++)
        {
            if (methods[i] && methods[i]->method_info == method.method)
                return i;
        }
        return 0;
    }
    return 0;
}

static bool derives_from(avm::Traits *traits, avm::Traits *base)
{
    for (int depth = 0; traits && base && depth < 32; traits = traits->base, depth++)
    {
        if (traits == base)
            return true;
    }
    return false;
}

// What the cleaner uses from the game: found by name, or by structure where the client lacks the
// names (key: fingerprint of the declaring class, position: among its own members of the kind;
// see game_layout.h). Each start with names checks the keys against the client; when a client
// update changed these classes, run once with TANOS_DEBUG=1 and paste the table it logs here.
// A new entry starts with key 0x0: the first start logs its key and position.
static const GameLayout::Spec SPECS[] = {
    { "TooltipControl", nullptr, GameLayout::CLASS, false, 0x350181e4aa48e2c2, 0 },
    { "TooltipControl", "getInstance", GameLayout::METHOD, true, 0x5a278a8946349fd1, 1 },
    { "TooltipControl", "toolTipsList", GameLayout::FIELD, false, 0x350181e4aa48e2c2, 0 },
    { "ToolTipHook", nullptr, GameLayout::CLASS, false, 0xc58eff1d2de7d2d9, 0 },
    { "ToolTipHook", "getTargetObject", GameLayout::METHOD, false, 0xc58eff1d2de7d2d9, 9 },
    { "ToolTipHook", "suicide", GameLayout::METHOD, false, 0xc58eff1d2de7d2d9, 10 },
    { "TooltipControl", "stickyToolTipsList", GameLayout::FIELD, false, 0x350181e4aa48e2c2, 1 },
    { "StickyToolTipHook", nullptr, GameLayout::CLASS, false, 0x17e10e877d73ed63, 0 },
    { "StickyToolTipHook", "getTargetObject", GameLayout::METHOD, false, 0x17e10e877d73ed63, 4 },
    { "StickyToolTipHook", "suicide", GameLayout::METHOD, false, 0x17e10e877d73ed63, 5 },
    { "VideoWindow", nullptr, GameLayout::CLASS, false, 0xa0b2eaa0955309f1, 0 },
    { "ScreenManager", nullptr, GameLayout::CLASS, false, 0xf6b0d1fc950a1848, 0 },
    { "ScreenManager", "_map", GameLayout::FIELD, false, 0xf6b0d1fc950a1848, 35 },
    { "Map", nullptr, GameLayout::CLASS, false, 0xd2d589e467c41eb6, 0 },
    { "Map", "_lockManager", GameLayout::FIELD, false, 0xd2d589e467c41eb6, 5 },
    { "LockManager", nullptr, GameLayout::CLASS, false, 0x992b016e638a96bb, 0 },
    { "LockManager", "targetChanged", GameLayout::FIELD, false, 0x992b016e638a96bb, 0 },
    { "Signal", nullptr, GameLayout::CLASS, false, 0x615dc9f18a7f2987, 0 },
    { "Signal", "slots", GameLayout::FIELD, false, 0xb02d16beb65ac202, 1 },
    { "SlotList", nullptr, GameLayout::CLASS, false, 0xc0b99341cc86adc1, 0 },
    { "SlotList", "nonEmpty", GameLayout::FIELD, false, 0xc0b99341cc86adc1, 2 },
    { "SlotList", "head", GameLayout::FIELD, false, 0xc0b99341cc86adc1, 0 },
    { "SlotList", "tail", GameLayout::FIELD, false, 0xc0b99341cc86adc1, 1 },
    { "Slot", nullptr, GameLayout::CLASS, false, 0xd1945ddc0a021e0b, 0 },
    { "Slot", "_listener", GameLayout::FIELD, false, 0xd1945ddc0a021e0b, 2 },
    { "Slot", "remove", GameLayout::METHOD, false, 0xd1945ddc0a021e0b, 4 },
    { "ShipUpgradeDisplay", nullptr, GameLayout::CLASS, false, 0x94aac8724b3792d1, 0 },
    { "ShipUpgradeDisplay", "_trait", GameLayout::FIELD, false, 0x94aac8724b3792d1, 2 },
    { "ShipUpgradeDisplay", "handleLockChanged", GameLayout::METHOD, false, 0x94aac8724b3792d1, 0 },
    { "ShipUpgradesTrait", "_owner", GameLayout::FIELD, false, 0x395e0720e439ad64, 0 },
    { "MapEntity", "_container", GameLayout::FIELD, false, 0x6afc1cfa32c3a2b8, 5 },
    { "TweenLite", nullptr, GameLayout::CLASS, false, 0x5233e12011cd2e1a, 0 },
    { "TweenLite", "version", GameLayout::FIELD, true, 0x3f967a4963aed823, 0 },
    { "TweenLite", "masterList", GameLayout::FIELD, true, 0x3f967a4963aed823, 10 },
    { "TweenLite", "collectRetiredTweens", GameLayout::METHOD, true, 0x3f967a4963aed823, 5 },
    { "TweenLite", "gc", GameLayout::FIELD, false, 0x7739d24d41943d67, 6 },
    { "TweenLite", "timeline", GameLayout::FIELD, false, 0x7739d24d41943d67, 8 },
    { "TweenLite", "nextNode", GameLayout::FIELD, false, 0x7739d24d41943d67, 16 },
    { "TweenLite", "prevNode", GameLayout::FIELD, false, 0x7739d24d41943d67, 17 },
    { "PrefabView3D", nullptr, GameLayout::CLASS, false, 0x56afdaebbdc3c76c, 0 },
    { "PrefabView3D", "dispose", GameLayout::METHOD, false, 0x56afdaebbdc3c76c, 0 },
    { "PrefabView3D", "handleAnimPlaybackComplete", GameLayout::METHOD, false, 0x56afdaebbdc3c76c, 12 },
    { "PrefabView3D", "_animators", GameLayout::FIELD, false, 0x56afdaebbdc3c76c, 6 },
    { "AnimatorBase", "_animationSet", GameLayout::FIELD, false, 0x76a8a36dacb93ad3, 7 },
    { "AnimationSetBase", "_animations", GameLayout::FIELD, false, 0x3778ac3d97145565, 1 },
    { "AnimationStateEvent", nullptr, GameLayout::CLASS, false, 0xe982342080dce893, 0 },
    { "AnimationStateEvent", "PLAYBACK_COMPLETE", GameLayout::FIELD, true, 0x479419c8e33ed7a8, 0 },
    { "PrefabMaterialManager", nullptr, GameLayout::CLASS, false, 0xaa401095bc9e93c4, 0 },
    { "PrefabMaterialManager", "dispose", GameLayout::METHOD, false, 0xaa401095bc9e93c4, 3 },
    { "PrefabMaterialManager", "_materialPrototype", GameLayout::FIELD, false, 0xaa401095bc9e93c4, 4 },
    { "PrefabMaterialManager", "_disposed", GameLayout::FIELD, false, 0xaa401095bc9e93c4, 6 },
    { "MaterialBase", "dispose", GameLayout::METHOD, false, 0xe80851e68f831e7b, 0 },
    { "OutOfRangeEffect3D", nullptr, GameLayout::CLASS, false, 0xbc16627a589fd537, 0 },
    { "OutOfRangeEffect3D", "removeAndCount", GameLayout::METHOD, false, 0xbc16627a589fd537, 2 },
    { "Mesh", nullptr, GameLayout::CLASS, false, 0x8bd39542e0daadf7, 0 },
    { "Mesh", "dispose", GameLayout::METHOD, false, 0x8bd39542e0daadf7, 3 },
    { "MultiPassMaterialBase", nullptr, GameLayout::CLASS, false, 0x466d34dc533eb4ec, 0 },
    { "MultiPassMaterialBase", "lightPicker", GameLayout::SETTER, false, 0x466d34dc533eb4ec, 6 },
    { "MultiPassMaterialBase", "_lightPicker", GameLayout::FIELD, false, 0xe80851e68f831e7b, 17 },
    { "MultiPassMaterialBase", "_effectsPass", GameLayout::FIELD, false, 0x466d34dc533eb4ec, 2 },
    { "SinglePassMaterialBase", nullptr, GameLayout::CLASS, false, 0x9d81e380d13b6695, 0 },
    { "SinglePassMaterialBase", "_screenPass", GameLayout::FIELD, false, 0x9d81e380d13b6695, 0 },
    { "MaterialBase", "_passes", GameLayout::FIELD, false, 0xe80851e68f831e7b, 11 },
    { "CompiledPass", "_passes", GameLayout::FIELD, false, 0x5d37dc7ff96defc0, 0 },
    { "MaterialPassBase", "_material", GameLayout::FIELD, false, 0x84b9c4374cd2ffd4, 0 },
    { "MaterialPassBase", "dispose", GameLayout::METHOD, false, 0x84b9c4374cd2ffd4, 0 },
    { "MaterialPassBase", nullptr, GameLayout::CLASS, false, 0x84b9c4374cd2ffd4, 0 },
    { "MaterialPassBase", "lightPicker", GameLayout::SETTER, false, 0x84b9c4374cd2ffd4, 8 },
    { "MaterialPassBase", "_lightPicker", GameLayout::FIELD, false, 0x84b9c4374cd2ffd4, 18 },
    { "ShaderMethodSetup", nullptr, GameLayout::CLASS, false, 0x5b55639081010ccf, 0 },
    { "ShaderMethodSetup", "removeMethod", GameLayout::METHOD, false, 0x5b55639081010ccf, 8 },
    { "ShadingMethodBase", nullptr, GameLayout::CLASS, false, 0x114916b75f903d72, 0 },
    { "ShadingMethodBase", "_passes", GameLayout::FIELD, false, 0x114916b75f903d72, 1 },
    { "Rocket3D", nullptr, GameLayout::CLASS, false, 0x85ab94322ff54450, 0 },
    { "Rocket3D", "disposeThis", GameLayout::METHOD, false, 0x85ab94322ff54450, 3 },
    { "Rocket3D", "_heatSeekingMesh", GameLayout::FIELD, false, 0x85ab94322ff54450, 18 },
    { "BezierRocket3D", nullptr, GameLayout::CLASS, false, 0x98394d81e78c3564, 0 },
    { "BezierRocket3D", "disposeThis", GameLayout::METHOD, false, 0x98394d81e78c3564, 9 },
    { "BezierRocket3D", "_heatSeekingMesh", GameLayout::FIELD, false, 0x98394d81e78c3564, 23 },
    { "TripleBezierRocket3D", nullptr, GameLayout::CLASS, false, 0x98394d81e78c3564, 0 },
    { "TripleBezierRocket3D", "disposeThis", GameLayout::METHOD, false, 0x98394d81e78c3564, 9 },
    { "TripleBezierRocket3D", "_heatSeekingMesh", GameLayout::FIELD, false, 0x98394d81e78c3564, 23 },
    { "RepairRobotEffect3D", nullptr, GameLayout::CLASS, false, 0x32148366ece24fb3, 0 },
    { "RepairRobotEffect3D", "cleanup", GameLayout::METHOD, false, 0x32148366ece24fb3, 4 },
    { "RepairRobotEffect3D", "_robots", GameLayout::FIELD, false, 0x32148366ece24fb3, 2 },
    { "RepairRobotEffect3D", "_sparks", GameLayout::FIELD, false, 0x32148366ece24fb3, 3 },
    { "RobotBehavior3D", "_sparks", GameLayout::FIELD, false, 0x4f26922a539bfa83, 0 },
    { "ParticleGroup", nullptr, GameLayout::CLASS, false, 0xc6d51df9fa24fd7b, 0 },
    { "ParticleGroup", "dispose", GameLayout::METHOD, false, 0xc6d51df9fa24fd7b, 2 },
    { "CannonShotEffect", nullptr, GameLayout::CLASS, false, 0x647177114a2098d5, 0 },
    { "CannonShotEffect", "_type", GameLayout::FIELD, false, 0xfd59de64edab46cb, 2 },
    { "EffectManager", nullptr, GameLayout::CLASS, false, 0x5b6c3900a2b26201, 0 },
    { "EffectManager", "playEffect", GameLayout::METHOD, false, 0x5b6c3900a2b26201, 0 },
    { "GeometryLoader", nullptr, GameLayout::CLASS, false, 0xe2af813a88696d98, 0 },
    { "GeometryLoader", "disposeGeometry", GameLayout::METHOD, false, 0xe2af813a88696d98, 5 },
    { "GeometryLoader", "_loaders", GameLayout::FIELD, false, 0x9808d44bc6fae188, 0 },
    { "GeometryLoader", "_pool", GameLayout::FIELD, false, 0x9808d44bc6fae188, 1 },
    { "TextureLoader", nullptr, GameLayout::CLASS, false, 0x7f9f59c9e47ea114, 0 },
    { "TextureLoader", "disposeTexture", GameLayout::METHOD, false, 0x7f9f59c9e47ea114, 6 },
    { "TextureLoader", "_loaders", GameLayout::FIELD, false, 0x9808d44bc6fae188, 0 },
    { "TextureLoader", "_pool", GameLayout::FIELD, false, 0x9808d44bc6fae188, 1 },
    { "SingleGeometryLoader", "_content", GameLayout::FIELD, false, 0xe6722edcccc410d8, 4 },
    { "SingleGeometryLoader", "lifetime", GameLayout::FIELD, false, 0xe6722edcccc410d8, 1 },
    { "SingleTextureLoader", "_content", GameLayout::FIELD, false, 0x7da28929477c9a97, 4 },
    { "SingleTextureLoader", "lifetime", GameLayout::FIELD, false, 0x7da28929477c9a97, 1 },
    { "UsageGroup", nullptr, GameLayout::CLASS, false, 0x685f203544dbce43, 0 },
    { "UsageGroup", "_usage", GameLayout::FIELD, false, 0x685f203544dbce43, 3 },
    { "UsageCounter", nullptr, GameLayout::CLASS, false, 0x1dab76a3575f2bda, 0 },
    { "UsageCounter", "_target", GameLayout::FIELD, false, 0x1dab76a3575f2bda, 2 },
    { "ObjectsPool", nullptr, GameLayout::CLASS, true, 0x7f313bec1068585e, 0 },
    { "ObjectsPool", "clearPool", GameLayout::METHOD, true, 0x7f313bec1068585e, 2 },
    { "ObjectsPool", "_pools", GameLayout::FIELD, true, 0x7f313bec1068585e, 1 },
    { "TileMapPoizone3D", nullptr, GameLayout::CLASS, false, 0xb6762eabdb603b2c, 0 },
    { "TileMapPoizone3D", "dispose", GameLayout::METHOD, false, 0xb6762eabdb603b2c, 0 },
    { "EntityBasicMaterial", nullptr, GameLayout::CLASS, false, 0xe2b52dabea8cefb6, 0 },
    { "ObjectContainer3D", "_children", GameLayout::FIELD, false, 0xf93ba495825dd1e2, 11 },
    { "Mesh", "_material", GameLayout::FIELD, false, 0x8bd39542e0daadf7, 2 },
    { "EntityCollector", nullptr, GameLayout::CLASS, false, 0x9e04b3ba2df66aba, 0 },
    { "EntityCollector", "clear", GameLayout::METHOD, false, 0x9e04b3ba2df66aba, 1 },
    { "EntityCollector", "_entityListItemPool", GameLayout::FIELD, false, 0x9e04b3ba2df66aba, 5 },
    { "EntityCollector", "_renderableListItemPool", GameLayout::FIELD, false, 0x9e04b3ba2df66aba, 4 },
    { "EntityListItemPool", nullptr, GameLayout::CLASS, false, 0x2c21d9b015ce4ddf, 0 },
    { "EntityListItemPool", "_pool", GameLayout::FIELD, false, 0x2c21d9b015ce4ddf, 0 },
    { "EntityListItemPool", "_index", GameLayout::FIELD, false, 0x2c21d9b015ce4ddf, 1 },
    { "RenderableListItemPool", nullptr, GameLayout::CLASS, false, 0x2c21d9b015ce4ddf, 0 },
    { "RenderableListItemPool", "_pool", GameLayout::FIELD, false, 0x2c21d9b015ce4ddf, 0 },
    { "RenderableListItemPool", "_index", GameLayout::FIELD, false, 0x2c21d9b015ce4ddf, 1 },
    { "AssemblyRecipeModel", nullptr, GameLayout::CLASS, false, 0x6cb76e19e8807870, 0 },
    { "AssemblyRecipeModel", "type", GameLayout::SETTER, false, 0x6cb76e19e8807870, 1 },
    { "AssemblyRecipeModel", "_type", GameLayout::FIELD, false, 0x6cb76e19e8807870, 4 },
    { "AssemblyRecipeModel", "_state", GameLayout::FIELD, false, 0x6cb76e19e8807870, 3 },
    { "AssemblyModel", nullptr, GameLayout::CLASS, false, 0xfb0c52d8a6fbc574, 0 },
    { "AssemblyModel", "internalRemove", GameLayout::METHOD, false, 0xfb0c52d8a6fbc574, 7 },
    { "AssemblyTemporaryType", "time", GameLayout::FIELD, false, 0x692f7aa8562d0f25, 0 },
    { "AssemblyTimerState", nullptr, GameLayout::CLASS, false, 0x7896755cc0bd7dcc, 0 },
    { "AssemblyTimerState", "dispose", GameLayout::METHOD, false, 0x7896755cc0bd7dcc, 0 },
    { "AssemblyTimerState", "timer", GameLayout::FIELD, false, 0x7896755cc0bd7dcc, 0 },
    { "BindableCountDown", nullptr, GameLayout::CLASS, false, 0xc04c284c69280fc3, 0 },
    { "BindableCountDown", "stop", GameLayout::METHOD, false, 0xc04c284c69280fc3, 3 },
    { "BindableCountDown", "_intervalId", GameLayout::FIELD, false, 0xc04c284c69280fc3, 2 },
    { "BoosterCategory", nullptr, GameLayout::CLASS, false, 0xf7f39d824b4ce165, 0 },
    { "BoosterCategory", "cleanup", GameLayout::METHOD, false, 0xf7f39d824b4ce165, 5 },
    { "BoosterCategory", "_activeBooster", GameLayout::FIELD, false, 0xf7f39d824b4ce165, 3 },
    { "PlayerBoosterItem", nullptr, GameLayout::CLASS, false, 0x7e5668e3c349e53b, 0 },
    { "PlayerBoosterItem", "countdown", GameLayout::FIELD, false, 0x7e5668e3c349e53b, 0 },
    { "Helper", nullptr, GameLayout::CLASS, true, 0x5b4f2b65abc93903, 0 },
    { "Helper", "clearCache", GameLayout::METHOD, true, 0x5b4f2b65abc93903, 1 },
    { "Helper", "_cache", GameLayout::FIELD, true, 0x5b4f2b65abc93903, 0 },
    { "LogView", nullptr, GameLayout::CLASS, false, 0x182e7415773ca1b4, 0 },
    { "LogView", "unshiftOutput", GameLayout::METHOD, false, 0x182e7415773ca1b4, 4 },
    { "LogView", "historyList", GameLayout::FIELD, false, 0x182e7415773ca1b4, 6 },
    { "LogView", "historyBars", GameLayout::FIELD, false, 0x182e7415773ca1b4, 7 },
    { "LogView", "historyInfos", GameLayout::FIELD, false, 0x182e7415773ca1b4, 8 },
    { "LogView", "_cleanedOutput", GameLayout::FIELD, false, 0x182e7415773ca1b4, 5 },
    { "MovieClipUtils", nullptr, GameLayout::CLASS, true, 0xe819c07fca3aef92, 0 },
    { "MovieClipUtils", "removeDisplayObject", GameLayout::METHOD, true, 0xe819c07fca3aef92, 6 },
    { "KronosGateProgressionView", nullptr, GameLayout::CLASS, false, 0xf0adb54517e94ca9, 0 },
    { "KronosGateProgressionView", "updateTextFieldsContent", GameLayout::METHOD, false, 0xf0adb54517e94ca9, 2 },
    { "ComponentView", "model", GameLayout::FIELD, false, 0x03a7dc8824476033, 0 },
    { "GalaxyGateBuilderModel", nullptr, GameLayout::CLASS, false, 0x72624733fd00e4af, 0 },
    { "GalaxyGateBuilderModel", "displayedGateID", GameLayout::FIELD, false, 0x72624733fd00e4af, 5 },
    { "UIInstanceRepository", nullptr, GameLayout::CLASS, false, 0xe5c5c88cfa22bac0, 0 },
    { "UIInstanceRepository", "repositoryInstances", GameLayout::FIELD, true, 0x9a1265e85c3efee3, 0 },
    { "UIInstanceRepository", "_instances", GameLayout::FIELD, false, 0xe5c5c88cfa22bac0, 0 },
    { "CommandCenterNewsRepository", nullptr, GameLayout::CLASS, false, 0xb52556c62b224282, 0 },
    { "CommandCenterNewsRepository", "parseNews", GameLayout::METHOD, false, 0xb52556c62b224282, 8 },
    { "CommandCenterNewsRepository", "_eventBasedNewsByType", GameLayout::FIELD, false, 0xb52556c62b224282, 4 },
    { "View", nullptr, GameLayout::CLASS, false, 0x9eedea40ef47fd3d, 0 },
    { "View", "registerMediator", GameLayout::METHOD, false, 0x9eedea40ef47fd3d, 4 },
    { "View", "mediatorMap", GameLayout::FIELD, false, 0x9eedea40ef47fd3d, 3 },
    { "Mediator", nullptr, GameLayout::CLASS, false, 0x9ec2b4a7550e2d03, 0 },
    { "Mediator", "mediatorName", GameLayout::FIELD, false, 0x9ec2b4a7550e2d03, 1 },
    { "LogWindowMediator", nullptr, GameLayout::CLASS, false, 0x64d4ceb54186048f, 0 },
    { "LogWindowMediator", "onRemove", GameLayout::METHOD, false, 0x64d4ceb54186048f, 2 },
    { "LockDisplay3D", nullptr, GameLayout::CLASS, false, 0xed10b48e35747b57, 0 },
    { "LockDisplay3D", "map", GameLayout::SETTER, false, 0xed10b48e35747b57, 0 },
    { "LockDisplay3D", "hideLock", GameLayout::METHOD, false, 0xed10b48e35747b57, 3 },
    { "LockDisplay3D", "_views", GameLayout::FIELD, false, 0xed10b48e35747b57, 0 },
    { "FileCollectionFinisher", nullptr, GameLayout::CLASS, false, 0xd71d2998a826079b, 0 },
    { "FileCollectionFinisher", "handleFileLoad", GameLayout::METHOD, false, 0xd71d2998a826079b, 14 },
    { "FileCollectionFinisher", "_fileVO", GameLayout::FIELD, false, 0xd71d2998a826079b, 10 },
    { "FileVO", nullptr, GameLayout::CLASS, false, 0x20b4f5caba6a5e1f, 0 },
    { "FileVO", "numTries", GameLayout::FIELD, false, 0x20b4f5caba6a5e1f, 5 },
    { "AlertEffect2D", nullptr, GameLayout::CLASS, false, 0x2bdc4886e31ecacd, 0 },
    { "AlertEffect2D", "disposeView", GameLayout::METHOD, false, 0x2bdc4886e31ecacd, 2 },
    { "MapView3D", nullptr, GameLayout::CLASS, false, 0x225e8d5f06930588, 0 },
    { "MapView3D", "load", GameLayout::METHOD, false, 0x225e8d5f06930588, 5 },
    { "MapView3D", "_updatables", GameLayout::FIELD, false, 0x225e8d5f06930588, 31 },
    { "OutOfRangeEffect3D", "_limiterParent", GameLayout::FIELD, false, 0xbc16627a589fd537, 4 },
    { "ObjectContainer3D", "dispose", GameLayout::METHOD, false, 0xf93ba495825dd1e2, 16 },
    { "BindableSmartCountDown", nullptr, GameLayout::CLASS, false, 0xd8b9bcb69b3f8c10, 0 },
    { "BindableSmartCountDown", "updateStepSize", GameLayout::METHOD, false, 0xd8b9bcb69b3f8c10, 0 },
    { "BindableSmartCountDown", "stop", GameLayout::METHOD, false, 0xd8b9bcb69b3f8c10, 3 },
    { "BindableSmartCountDown", "_intervalId", GameLayout::FIELD, false, 0xd8b9bcb69b3f8c10, 2 },
    { "BindableSmartCountDown", "_stepsInMilisecs", GameLayout::FIELD, false, 0xd8b9bcb69b3f8c10, 0 },
    { "BindableSmartCountDown", "_factorToMilis", GameLayout::FIELD, false, 0xd8b9bcb69b3f8c10, 4 },
    // BindableInt has the same structure as BindableNumber: both classes in the table, same key
    { "BindableNumber", nullptr, GameLayout::CLASS, false, 0x7b2ecbfe1ca58975, 0 },
    { "BindableInt", nullptr, GameLayout::CLASS, false, 0x7b2ecbfe1ca58975, 0 },
    { "BindableNumber", "_value", GameLayout::FIELD, false, 0x7b2ecbfe1ca58975, 3 },
    { "MapEntity", nullptr, GameLayout::CLASS, false, 0x6afc1cfa32c3a2b8, 0 },
    { "MapEntity", "removeTrait", GameLayout::METHOD, false, 0x6afc1cfa32c3a2b8, 5 },
    { "TimerIconTrait", nullptr, GameLayout::CLASS, false, 0x2417a5b655eccc80, 0 },
    { "TimerIconTrait", "seconds", GameLayout::FIELD, false, 0x2417a5b655eccc80, 0 },
    { "ParticlesLoader", nullptr, GameLayout::CLASS, false, 0x4984e419043ffda8, 0 },
    { "ParticlesLoader", "reset", GameLayout::METHOD, false, 0x4984e419043ffda8, 0 },
    { "ParticlesLoader", "_loaders", GameLayout::FIELD, false, 0x9808d44bc6fae188, 0 },
    { "Loader3D", nullptr, GameLayout::CLASS, false, 0x5237c0fb406e6b9b, 0 },
    { "MaterialBase", "_owners", GameLayout::FIELD, false, 0xe80851e68f831e7b, 7 },
    { "SubMesh", "_parentMesh", GameLayout::FIELD, false, 0x11ee28d3a2226b56, 1 },
    { "Engines3D", nullptr, GameLayout::CLASS, false, 0xc79892a54208f9c7, 0 },
    { "Engines3D", "disposeEffects", GameLayout::METHOD, false, 0xc79892a54208f9c7, 8 },
    { "Engines3D", "_engineViews", GameLayout::FIELD, false, 0xc79892a54208f9c7, 1 },
    { "Engines3D", "_speedBuffViews", GameLayout::FIELD, false, 0xc79892a54208f9c7, 7 },
    { "ParticleGroup", "_animator", GameLayout::FIELD, false, 0xc6d51df9fa24fd7b, 0 },
    { "ParticleGroup", "_particleMeshes", GameLayout::FIELD, false, 0xc6d51df9fa24fd7b, 1 },
    { "ParticleGroupAnimator", nullptr, GameLayout::CLASS, false, 0xa71062f8c685dbe6, 0 },
    { "ParticleGroupAnimator", "dispose", GameLayout::METHOD, false, 0xa71062f8c685dbe6, 0 },
    { "FeatureInitCommand", nullptr, GameLayout::CLASS, false, 0x3c2b3b2885d99d5b, 0 },
    { "FeatureInitCommand", "spaceSearchMissionsData", GameLayout::FIELD, false, 0x3c2b3b2885d99d5b, 0 },
    { "FeatureInitCommand", "spaceSearchRewardsData", GameLayout::FIELD, false, 0x3c2b3b2885d99d5b, 1 },
    { "FeatureInitCommand", "spaceSearchUIData", GameLayout::FIELD, false, 0x3c2b3b2885d99d5b, 2 },
    { "FeatureInitCommand", "onSpaceSearchChanged", GameLayout::METHOD, false, 0x3c2b3b2885d99d5b, 1 },
    { "TabSpaceSearchMissionsData", nullptr, GameLayout::CLASS, false, 0xbae9006835ea29d4, 0 },
    { "TabSpaceSearchMissionsData", "changed", GameLayout::FIELD, false, 0xbae9006835ea29d4, 2 },
    { "TabSpaceSearchRewardsData", nullptr, GameLayout::CLASS, false, 0x341b949384938a74, 0 },
    { "TabSpaceSearchRewardsData", "changed", GameLayout::FIELD, false, 0x341b949384938a74, 0 },
    { "SpaceSearchUIData", nullptr, GameLayout::CLASS, false, 0xa7101321443970a7, 0 },
    { "SpaceSearchUIData", "changed", GameLayout::FIELD, false, 0xa7101321443970a7, 6 },
    { "BattlePassUIData", nullptr, GameLayout::CLASS, false, 0xf08bf116f651fcd6, 0 },
    { "BattlePassUIData", "updateInfo", GameLayout::METHOD, false, 0xf08bf116f651fcd6, 1 },
    { "BattlePassUIData", "_objectives", GameLayout::FIELD, false, 0xf08bf116f651fcd6, 2 },
    { "BattlePassExchangeDataAssigner", nullptr, GameLayout::CLASS, false, 0xc45a59326b88560a, 0 },
    { "BattlePassExchangeDataAssigner", "loadSingleRewardImage", GameLayout::METHOD, false, 0xc45a59326b88560a, 1 },
    { "BattlePassExchangeDataAssigner", "loadMultipleRewardImage", GameLayout::METHOD, false, 0xc45a59326b88560a, 2 },
    { "BattlePassExchangeDataAssigner", "_rewardImg", GameLayout::FIELD, false, 0xc45a59326b88560a, 0 },
    { "ItemLoader", nullptr, GameLayout::CLASS, false, 0xf78853f7a84b5d34, 0 },
    { "ItemPackageLoader", nullptr, GameLayout::CLASS, false, 0x1be45dd557c08536, 0 },
    { "ImageSlideShow", nullptr, GameLayout::CLASS, false, 0x62f13539d5401143, 0 },
    { "ImageSlideShow", "handlePlaybackTimeCompleteEvent", GameLayout::METHOD, false, 0x62f13539d5401143, 8 },
    { "DamageEffect2D", nullptr, GameLayout::CLASS, false, 0x555c57d07540a689, 0 },
    { "DamageEffect2D", "shipDamageLookUp", GameLayout::FIELD, true, 0x798d5156f4cdd91c, 0 },
    { "DictionaryExtensions", nullptr, GameLayout::CLASS, true, 0x0bb1524f69c619a4, 0 },
    { "DictionaryExtensions", "remove", GameLayout::METHOD, true, 0x0bb1524f69c619a4, 3 },
    { "Settings", nullptr, GameLayout::CLASS, true, 0x29bc16b66b43a884, 0 },
    { "Settings", "hoverShips", GameLayout::FIELD, true, 0x29bc16b66b43a884, 54 },
    { "BindableBoolean", nullptr, GameLayout::CLASS, false, 0xf77d75bd060e4d52, 0 },
    { "BindableBoolean", "changed", GameLayout::FIELD, false, 0xf77d75bd060e4d52, 0 },
    { "Ship2D", nullptr, GameLayout::CLASS, false, 0x5629d6e1d6381193, 0 },
    { "Ship2D", "_trait", GameLayout::FIELD, false, 0x5629d6e1d6381193, 3 },
    { "Ship2D", "updateFloating", GameLayout::METHOD, false, 0x5629d6e1d6381193, 6 },
    { "OutOfRangeEffect2D", nullptr, GameLayout::CLASS, false, 0xd14ee48558dce97d, 0 },
    { "OutOfRangeEffect2D", "handlePositionChanged", GameLayout::METHOD, false, 0x058f53c2cebcaca1, 1 },
    { "OutOfRangeEffect2D", "disposeView", GameLayout::METHOD, false, 0x058f53c2cebcaca1, 0 },
    { "Map", "hero", GameLayout::GETTER, false, 0xd2d589e467c41eb6, 5 },
    { "MapEntity", "_position", GameLayout::FIELD, false, 0x6afc1cfa32c3a2b8, 1 },
    { "BindablePointLite", nullptr, GameLayout::CLASS, false, 0x715d285639ec1a93, 0 },
    { "BindablePointLite", "changed", GameLayout::FIELD, false, 0x715d285639ec1a93, 0 },
    { "DefaultMaterialManager", nullptr, GameLayout::CLASS, true, 0x2055f8ee0f88ed3a, 0 },
    { "DefaultMaterialManager", "_defaultMaterial", GameLayout::FIELD, true, 0x2055f8ee0f88ed3a, 1 },
    { "Trident", nullptr, GameLayout::CLASS, false, 0xf776a3fe72cb14f2, 0 },
    { "NewLazyFileCollectionLoader", nullptr, GameLayout::CLASS, false, 0xcbe9b8d1eb39e4dc, 0 },
    { "NewLazyFileCollectionLoader", "assetLoaded", GameLayout::METHOD, false, 0xcbe9b8d1eb39e4dc, 1 },
    { "NewLazyFileCollectionLoader", "_onRemoveCallback", GameLayout::FIELD, false, 0xcbe9b8d1eb39e4dc, 4 },
    { "AssetsProxy", nullptr, GameLayout::CLASS, false, 0xfe3c3c9d68045ed6, 0 },
    { "AssetsProxy", "onRemoveNewLazyFileCollectionLoaderCallback", GameLayout::METHOD, false, 0xfe3c3c9d68045ed6, 11 },
    { "TweenLite", "kill", GameLayout::METHOD, false, 0x7739d24d41943d67, 9 },
    { "TimelineMax", nullptr, GameLayout::CLASS, false, 0x021638a2b59133a5, 0 },
    { "StandartViewContainer", nullptr, GameLayout::CLASS, false, 0x6dda40b3ef533157, 0 },
    { "StandartViewContainer", "dispose", GameLayout::METHOD, false, 0x6dda40b3ef533157, 8 },
    { "StandartViewContainer", "_tweens", GameLayout::FIELD, false, 0x6dda40b3ef533157, 6 },
    { "FactoryTween", nullptr, GameLayout::CLASS, false, 0x8e8c19b1242fd526, 0 },
    { "FactoryTween", "_timeline", GameLayout::FIELD, false, 0x8e8c19b1242fd526, 0 },
    { "UberBackgroundElement2D", nullptr, GameLayout::CLASS, false, 0x426c534a94c9c2ad, 0 },
    { "UberBackgroundElement2D", "unloadView", GameLayout::METHOD, false, 0x426c534a94c9c2ad, 3 },
    { "UberBackgroundElement2D", "_descriptor", GameLayout::FIELD, false, 0x426c534a94c9c2ad, 8 },
    { "ScatterLaserEffect3D", nullptr, GameLayout::CLASS, false, 0xa41681c63842b047, 0 },
    { "ScatterLaserEffect3D", "disposeView", GameLayout::METHOD, false, 0xa41681c63842b047, 4 },
    { "ScatterLaserEffect3D", "handleQualityChanged", GameLayout::METHOD, false, 0xa41681c63842b047, 0 },
    { "Settings3D", nullptr, GameLayout::CLASS, true, 0xb7a164f43de4e30f, 0 },
    { "Settings3D", "effects", GameLayout::FIELD, true, 0xb7a164f43de4e30f, 2 },
    { "BindableSettings", nullptr, GameLayout::CLASS, false, 0x395f1c83d9d5aecf, 0 },
    { "BindableSettings", "max", GameLayout::FIELD, false, 0x395f1c83d9d5aecf, 4 },
    { "AudioManager", nullptr, GameLayout::CLASS, true, 0x93ca805fbd6da68d, 0 },
    { "AudioManager", "currentlyPlayingStackingSounds", GameLayout::FIELD, true, 0x93ca805fbd6da68d, 9 },
    { "AudioManager", "removeLoop", GameLayout::METHOD, true, 0x93ca805fbd6da68d, 18 },
    { "UnloadFinisherProxy", nullptr, GameLayout::CLASS, false, 0x0e8be844cf0a3725, 0 },
    { "UnloadFinisherProxy", "addFinisher", GameLayout::METHOD, false, 0x0e8be844cf0a3725, 2 },
    { "Proxy", nullptr, GameLayout::CLASS, false, 0xa9056e4ec51d71ea, 0 },
    { "Proxy", "data", GameLayout::FIELD, false, 0xa9056e4ec51d71ea, 0 },
    { "DefaultFinisher", nullptr, GameLayout::CLASS, false, 0xf305cff81a240322, 0 },
    { "FileCollectionFinisher", "_data", GameLayout::FIELD, false, 0xd71d2998a826079b, 0 },
    { "ShipHUD", nullptr, GameLayout::CLASS, false, 0x25bb9da74077dcda, 0 },
    { "ShipHUD", "traitAdded", GameLayout::METHOD, false, 0x25bb9da74077dcda, 4 },
    { "ShipHUD", "_trait2view", GameLayout::FIELD, false, 0x25bb9da74077dcda, 1 },
    { "ShipHUD", "_entity", GameLayout::FIELD, false, 0x25bb9da74077dcda, 0 },
    { "EntityTraitContainer", "_traits", GameLayout::FIELD, false, 0xe35753a589679ac4, 2 },
    { "EntityTraitBase", "_owner", GameLayout::FIELD, false, 0x395e0720e439ad64, 0 },
    { "EmpEffect3D", nullptr, GameLayout::CLASS, true, 0x1c1a9348ec993320, 0 },
    { "Particle3D", nullptr, GameLayout::CLASS, false, 0x82670233176c66d8, 0 },
    { "Particle3D", "initAndPlay", GameLayout::METHOD, false, 0x82670233176c66d8, 7 },
    { "Particle3D", "_view", GameLayout::FIELD, false, 0x82670233176c66d8, 23 },
    { "Particle3D", "_autoDisposeDelayMs", GameLayout::FIELD, false, 0x82670233176c66d8, 17 },
    { "ParticleGroup", "_eventList", GameLayout::FIELD, false, 0xc6d51df9fa24fd7b, 6 },
    { "ScreenManager", "_mapView", GameLayout::FIELD, false, 0xf6b0d1fc950a1848, 30 },
    { "DarkOrbitMapView3D", nullptr, GameLayout::CLASS, false, 0xb67133577987f0ed, 0 },
    { "DarkOrbitMapView3D", "_map", GameLayout::FIELD, false, 0xb67133577987f0ed, 4 },
    { "MapView3D", "removeUpdatable", GameLayout::METHOD, false, 0x225e8d5f06930588, 2 },
    // the frame limiter's (frame_limiter.cpp)
    { "Profiler", nullptr, GameLayout::CLASS, false, 0x57b147dd65db3b7f, 0 },
    { "Profiler", "updateTimer", GameLayout::METHOD, false, 0x57b147dd65db3b7f, 3 },
};

// ---- common ----

void LeakCleaner::reset()
{
    std::copy(std::begin(DEFAULT_STATS), std::end(DEFAULT_STATS), std::begin(m_stats));
    m_resolved = false;
    m_layout_resolved = false;
    m_layout.clear();
    m_last_prune = 0;
    m_last_log = flash_ipc::now_ms();
    m_debug = getenv("TANOS_DEBUG") != nullptr;
    m_slot_names.clear();
    m_method_indices.clear();
    m_class_checks.clear();
    m_cache_generation = avm::cache_generation();
    m_tooltips = {};
    m_ships = {};
    m_ships2d = {};
    m_range_views = {};
    m_range_effects = {};
    m_axes = {};
    m_features = {};
    m_tween_lite = nullptr;
    m_views = {};
    m_lights = {};
    m_render_passes.clear();
    m_builder = {};
    m_lists = {};
    m_sounds = {};
    m_unload = {};
    m_cannon_shot = nullptr;
}

bool LeakCleaner::installed() const
{
    return m_game.m_installed;
}

bool LeakCleaner::ours(avm::ScriptObject *obj) const
{
    return obj && avm::get_block_header(obj)->gc == m_game.m_gc;
}

bool LeakCleaner::disable(Part part, const char *why)
{
    auto &s = m_stats[part];
    if (!s.disabled)
        utils::log("[cleaner: {}] disabled: {}\n", s.name, why);
    s.disabled = true;
    s.ready = false;
    return false;
}

bool LeakCleaner::ready(Part part)
{
    m_stats[part].ready = true;
    return true;
}

void LeakCleaner::count(Part part, uint64_t n)
{
    m_stats[part].pending += n;
    m_stats[part].total += n;
}

void LeakCleaner::log_released(uint64_t now)
{
    if (now - m_last_log < 60000)
        return;
    m_last_log = now;
    // one line: what each part released in the last minute (TANOS_DEBUG: a line per part, with totals)
    std::string line;
    for (auto &s : m_stats)
    {
        if (!s.pending)
            continue;
        if (m_debug)
            utils::log("[cleaner: {}] {} {} {} ({} in total)\n", s.name, s.verb, s.pending, s.what, s.total);
        line += utils::format("{}{}:{}", line.empty() ? "" : ", ", s.name, s.pending);
        s.pending = 0;
    }
    if (line.empty())
        return;
    if (m_debug)
        utils::log("[cleaner] GC heap used {} MB\n", flash_stuff::gc_heap_used_mb());
    else
        utils::log("[cleaner] {} (GC heap {} MB)\n", line, flash_stuff::gc_heap_used_mb());
}

void LeakCleaner::tick()
{
    // what the parts use from the game (reads the game's code, never calls into the VM)
    if (!m_layout_resolved)
    {
        m_layout_resolved = true;
        m_layout.resolve(m_game.m_const_pool, m_game.m_main, SPECS, sizeof(SPECS) / sizeof(SPECS[0]),
                         getenv("TANOS_LAYOUT_BY_STRUCTURE") != nullptr);
    }

    // periodic parts: their lists are walked, nothing tells when an entry goes stale
    const uint64_t now = flash_ipc::now_ms();
    if (now - m_last_prune >= 15000)
    {
        m_last_prune = now;
        prune_tooltips();
        if (!installed())
            return;
        prune_ship_listeners();
        if (!installed())
            return;
        prune_damage_counts();
        if (!installed())
            return;
        prune_hover_listeners();
        if (!installed())
            return;
        prune_range_views();
        if (!installed())
            return;
        prune_range_effects();
        if (!installed())
            return;
        dispose_debug_axes();
        if (!installed())
            return;
        prune_list_items();
        if (!installed())
            return;
        prune_sounds();
        if (!installed())
            return;
    }

    // the others hook the game method where the leak starts, once
    if (!m_resolved)
    {
        m_resolved = true;
        for (bool (LeakCleaner::*resolve)() : { &LeakCleaner::resolve_tweens, &LeakCleaner::resolve_views,
                                                &LeakCleaner::resolve_materials, &LeakCleaner::resolve_markers,
                                                &LeakCleaner::resolve_lights, &LeakCleaner::resolve_particles,
                                                &LeakCleaner::resolve_cannons, &LeakCleaner::resolve_models,
                                                &LeakCleaner::resolve_meshes, &LeakCleaner::resolve_zones,
                                                &LeakCleaner::resolve_renders, &LeakCleaner::resolve_countdowns,
                                                &LeakCleaner::resolve_logs, &LeakCleaner::resolve_news,
                                                &LeakCleaner::resolve_features, &LeakCleaner::resolve_downloads })
        {
            (this->*resolve)();
            if (!installed())
                return;
        }
        std::string parts;
        for (auto &s : m_stats)
        {
            if (s.ready)
                parts += (parts.empty() ? "" : ", ") + std::string(s.name);
        }
        utils::log("[cleaner] ready: {}\n", parts.empty() ? std::string("none") : parts);
    }

    log_released(now);
}

avm::MethodEnv *LeakCleaner::hookable(avm::VTable *vtable, const char *method, const char **why, GameLayout::Kind kind)
{
    const GameLayout::Binding *b = vtable ? m_layout.member(vtable->traits, method, kind) : nullptr;
    uint32_t index = b ? declared_method_index(vtable, *b) : 0;
    avm::MethodEnv *env = index ? vtable->methods[index] : nullptr;
    if (!env || !env->method_info)
    {
        *why = "method not found";
        return nullptr;
    }
    // hooks are found by method id: never take over another hook's entry
    auto &hooks = m_game.m_hooks;
    auto it = hooks.find(env->method_info->id);
    if (it != hooks.end() && !it->second.removed)
    {
        *why = "method id already hooked";
        return nullptr;
    }
    return env;
}

avm::ScriptObject *LeakCleaner::class_object(const char *class_name, const char **why)
{
    const auto &classes = m_layout.classes(class_name);
    if (classes.size() != 1)
    {
        *why = classes.empty() ? "class not found" : "class not unique";
        return nullptr;
    }
    avm::ScriptObject *cls = m_layout.class_object(classes[0]);
    if (!cls)
        *why = "class object not found";
    return cls;
}

avm::VTable *LeakCleaner::instance_vtable(const char *class_name, const char **why)
{
    avm::ScriptObject *cls = class_object(class_name, why);
    return cls ? cls->vtable->ivtable : nullptr;
}

void LeakCleaner::hook_before(avm::MethodEnv *env, HookFn fn)
{
    m_game.hook_flash_function(env, [fn = std::move(fn)](avm::MethodEnv *, uint32_t argc, uintptr_t *argv)
    {
        fn(this_object(argv), argc, argv);
    });
}

bool LeakCleaner::hook_skip_if(avm::MethodEnv *env, SkipFn fn, const char **why)
{
    // a skipped call returns undefined: only for methods whose callers expect nothing back
    avm::MethodSignature *sig = env->method_info ? flash_stuff::get_method_signature(env->method_info) : nullptr;
    avm::Traits *ret = sig ? sig->_returnTraits : nullptr;
    if (!ret || ret->builtinType != avm::BUILTIN_void)
    {
        *why = "method doesn't return void";
        return false;
    }
    m_game.hook_flash_function(env, nullptr, [fn = std::move(fn)](avm::MethodEnv *, uint32_t argc, uintptr_t *argv)
    {
        return fn(this_object(argv), argc, argv);
    });
    return true;
}

bool LeakCleaner::hook_classes(Part part, std::initializer_list<std::pair<const char *, const char *>> class_methods,
                               std::initializer_list<const char *> fields, const HookFn &fn, bool optional)
{
    std::string skipped;
    bool any = false;
    std::unordered_set<int32_t> hooked;   // classes of the same structure come with each of their names
    for (auto [name, method] : class_methods)
    {
        const auto &classes = m_layout.classes(name);
        if (classes.empty())
            skipped += utils::format("{}{}: class not found", skipped.empty() ? "" : ", ", name);
        for (avm::Traits *traits : classes)
        {
            const char *why = nullptr;
            avm::ScriptObject *cls = m_layout.class_object(traits);
            avm::VTable *ivtable = cls ? cls->vtable->ivtable : nullptr;
            avm::MethodEnv *env = nullptr;
            if (!ivtable)
                why = "class object not found";
            else if (!std::all_of(fields.begin(), fields.end(), [this, ivtable](const char *field)
                                  { return m_layout.member(ivtable->traits, field, GameLayout::FIELD) != nullptr; }))
                why = "fields not found";
            else if (const GameLayout::Binding *b = m_layout.member(ivtable->traits, method, GameLayout::METHOD))
            {
                const uint32_t index = declared_method_index(ivtable, *b);
                avm::MethodEnv *mine = index ? ivtable->methods[index] : nullptr;
                if (mine && mine->method_info && hooked.count(mine->method_info->id))
                    continue;
                env = hookable(ivtable, method, &why);
            }
            if (!env)
            {
                skipped += utils::format("{}{}.{}: {}", skipped.empty() ? "" : ", ", name, method, why ? why : "not found");
                continue;
            }
            hooked.insert(env->method_info->id);
            hook_before(env, fn);
            any = true;
        }
    }
    if (!any && !optional)
        return disable(part, skipped.c_str());
    if (!skipped.empty())
        utils::log("[cleaner: {}] not cleaned: {}\n", m_stats[part].name, skipped);
    return optional ? any : ready(part);
}

void LeakCleaner::check_caches()
{
    const uint32_t generation = avm::cache_generation();
    if (generation == m_cache_generation)
        return;
    m_slot_names.clear();
    m_method_indices.clear();
    m_class_checks.clear();
    m_cache_generation = generation;
}

// Exact multiname of a slot obj's class (or a base class) declares, nullptr if none
avm::Multiname *LeakCleaner::slot_name(avm::ScriptObject *obj, const char *name)
{
    check_caches();
    const LookupKey key { obj->vtable->traits, name };
    auto it = m_slot_names.find(key);
    if (it == m_slot_names.end())
    {
        const GameLayout::Binding *b = m_layout.member(obj->vtable->traits, name, GameLayout::FIELD);
        it = m_slot_names.emplace(key, b ? b->name : nullptr).first;
    }
    return it->second;
}

// Exact name of the position-th field obj's own class declares, nullptr if none
avm::Multiname *LeakCleaner::own_field(avm::ScriptObject *obj, uint16_t position)
{
    static const char *const TAGS[] = { "#0", "#1", "#2", "#3" };   // cache keys, apart from slot names
    if (position >= sizeof(TAGS) / sizeof(TAGS[0]))
        return nullptr;
    check_caches();
    const LookupKey key { obj->vtable->traits, TAGS[position] };
    auto it = m_slot_names.find(key);
    if (it == m_slot_names.end())
        it = m_slot_names.emplace(key, m_layout.own_field(obj->vtable->traits, position)).first;
    return it->second;
}

uint32_t LeakCleaner::method_of(avm::ScriptObject *obj, const char *name)
{
    check_caches();
    const LookupKey key { obj->vtable, name };
    auto it = m_method_indices.find(key);
    if (it == m_method_indices.end())
    {
        uint32_t index = 0;
        if (m_layout.known(name, GameLayout::METHOD))
        {
            if (const GameLayout::Binding *b = m_layout.member(obj->vtable->traits, name, GameLayout::METHOD))
                index = declared_method_index(obj->vtable, *b);
        }
        else
            index = obj->vtable->method_index(name);   // Flash's own (removeEventListener)
        it = m_method_indices.emplace(key, index).first;
    }
    return it->second;
}

bool LeakCleaner::is_class(avm::ScriptObject *obj, const char *class_name)
{
    check_caches();
    const LookupKey key { obj->vtable->traits, class_name };
    auto it = m_class_checks.find(key);
    if (it == m_class_checks.end())
    {
        bool is = false;
        if (m_layout.known(class_name, GameLayout::CLASS))
        {
            const auto &classes = m_layout.classes(class_name);
            is = std::find(classes.begin(), classes.end(), obj->vtable->traits) != classes.end();
        }
        else
            is = obj->vtable->traits->name() == class_name;   // Flash's own (Array, Dictionary, ...)
        it = m_class_checks.emplace(key, is).first;
    }
    return it->second;
}

// Value of a slot obj's class (or a base class) declares, 0 if it declares none: getproperty of
// a name the object doesn't have would throw through our frames
Atom LeakCleaner::read_slot(avm::ScriptObject *obj, const char *name)
{
    avm::Multiname *mn = slot_name(obj, name);
    return mn ? flash_stuff::get_property(obj, mn) : 0;
}

// setproperty of a slot obj's class (or a base class) declares; false if it declares none
bool LeakCleaner::write_slot(avm::ScriptObject *obj, const char *name, Atom value)
{
    avm::Multiname *mn = slot_name(obj, name);
    if (!mn)
        return false;
    flash_stuff::set_property(obj, mn, value);
    return true;
}

// Elements of a Vector.<SomeClass> (ObjectVectorObject: storage block, u32 length, atoms from the
// block's first item; measured), nulls included. False (none) for anything else.
bool LeakCleaner::vector_atoms(avm::ScriptObject *vec, std::vector<Atom> &out)
{
    static const char OBJECT_VECTOR[] = "Vector.<object>";   // m_class_checks key
    if (!vec)
        return false;
    check_caches();
    const LookupKey key { vec->vtable->traits, OBJECT_VECTOR };
    auto it = m_class_checks.find(key);
    if (it == m_class_checks.end())
    {
        const std::string name = vec->get_name();
        it = m_class_checks.emplace(key, name.rfind("Vector.<", 0) == 0 && name.back() != '$'
                                             && name != "Vector.<int>" && name != "Vector.<uint>"
                                             && name != "Vector.<Number>").first;
    }
    if (!it->second)
        return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(vec);
    const uintptr_t storage = memory::read<uintptr_t>(base + offsets::vector_storage);
    const uint32_t length = memory::read<uint32_t>(base + offsets::vector_length);
    if (!storage || avm::get_block_header(reinterpret_cast<void *>(storage))->gc != m_game.m_gc
        || offsets::list_first_item + size_t(length) * sizeof(Atom)
               > avm::get_block_header(reinterpret_cast<void *>(storage))->size)
        return false;
    out.reserve(out.size() + length);
    for (uint32_t i = 0; i < length; i++)
        out.push_back(memory::read<Atom>(storage + offsets::list_first_item + i * sizeof(Atom)));
    return true;
}

// The objects of a Vector.<SomeClass>, without its nulls
std::vector<avm::ScriptObject *> LeakCleaner::vector_objects(avm::ScriptObject *vec)
{
    std::vector<Atom> atoms;
    std::vector<avm::ScriptObject *> out;
    if (!vector_atoms(vec, atoms))
        return out;
    for (Atom a : atoms)
    {
        if (avm::ScriptObject *o = as_object(a))
            out.push_back(o);
    }
    return out;
}

// Object values of a Dictionary: HeapHashtable at traits->hashTableOffset, its atoms block (u8 log
// capacity, key/value pairs after the block's first word; empty key 0, deleted key 4; measured)
bool LeakCleaner::dictionary_values(avm::ScriptObject *dict, std::vector<avm::ScriptObject *> &out)
{
    std::vector<std::pair<Atom, Atom>> entries;
    if (!dictionary_entries(dict, entries))
        return false;
    for (auto &[key, value] : entries)
    {
        if (avm::ScriptObject *object = as_object(value))
            out.push_back(object);
    }
    return true;
}

// Key and value atoms of a Dictionary (same layout as dictionary_values)
bool LeakCleaner::dictionary_entries(avm::ScriptObject *dict, std::vector<std::pair<Atom, Atom>> &out)
{
    if (!ours(dict) || !is_class(dict, "Dictionary"))
        return false;
    avm::GC *gc = m_game.m_gc;
    const uint32_t table_at = dict->vtable->traits->hashTableOffset;
    const uintptr_t table = table_at ? memory::read<uintptr_t>(reinterpret_cast<uintptr_t>(dict) + table_at) : 0;
    if (!table || avm::get_block_header(reinterpret_cast<void *>(table))->gc != gc)
        return false;
    return hashtable_entries(table + offsets::hashtable_atoms, out);
}

// Key and value atoms of a plain Object's dynamic properties ({ a: 1, ... }): the object holds its
// InlineHashtable itself, at traits->hashTableOffset (a Dictionary holds a pointer to one there)
bool LeakCleaner::object_entries(avm::ScriptObject *obj, std::vector<std::pair<Atom, Atom>> &out)
{
    if (!ours(obj) || !is_class(obj, "Object"))
        return false;
    const uint32_t table_at = obj->vtable->traits->hashTableOffset;
    return table_at && hashtable_entries(reinterpret_cast<uintptr_t>(obj) + table_at, out);
}

// Key and value atoms of the InlineHashtable at table: atoms block | 3 flag bits, then the u8 log
// capacity (offsets are from the HeapHashtable holding one); the block: vptr, then key/value pairs
bool LeakCleaner::hashtable_entries(uintptr_t table, std::vector<std::pair<Atom, Atom>> &out)
{
    avm::GC *gc = m_game.m_gc;
    const uintptr_t block = memory::read<uintptr_t>(table) & ~uintptr_t(7);
    const uint8_t log_capacity = memory::read<uint8_t>(table + offsets::hashtable_log_capacity - offsets::hashtable_atoms);
    const size_t capacity = log_capacity ? size_t(1) << (log_capacity - 1) : 0;
    if (!block || log_capacity > 24 || avm::get_block_header(reinterpret_cast<void *>(block))->gc != gc
        || offsets::hashtable_first_atom + capacity * sizeof(Atom)
               > avm::get_block_header(reinterpret_cast<void *>(block))->size)
        return false;
    const Atom *atoms = reinterpret_cast<const Atom *>(block + offsets::hashtable_first_atom);
    for (size_t i = 0; i + 1 < capacity; i += 2)
    {
        if (atoms[i] == 0 || atoms[i] == 4)
            continue; // empty / deleted key
        out.emplace_back(atoms[i], atoms[i + 1]);
    }
    return true;
}

// ---- tooltips ----

bool LeakCleaner::resolve_tooltips()
{
    const char *why = nullptr;
    avm::ScriptObject *cls = class_object("TooltipControl", &why);
    if (!cls)
        return disable(TOOLTIPS, why);

    // the game's own TooltipControl.getInstance() (static: the class object is 'this')
    uint32_t get_instance = method_of(cls, "getInstance");
    if (!get_instance)
        return disable(TOOLTIPS, "TooltipControl.getInstance not found");
    auto *control = avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(cls->call(get_instance)));
    if (!control || !is_class(control, "TooltipControl"))
        return disable(TOOLTIPS, "unexpected TooltipControl instance");

    TooltipList &tooltips = m_tooltips.lists[0];
    tooltips.list_mn = slot_name(control, tooltips.field);
    if (!tooltips.list_mn)
        return disable(TOOLTIPS, "TooltipControl.toolTipsList not found");
    // sticky tooltips: video windows only (the tooltips are cleaned without them)
    TooltipList &sticky = m_tooltips.lists[1];
    const auto &video = m_layout.classes("VideoWindow");
    sticky.list_mn = video.size() == 1 && !m_layout.classes(sticky.hook_class).empty() ? slot_name(control, sticky.field) : nullptr;
    sticky.only_targets = sticky.list_mn ? video[0] : nullptr;
    if (!sticky.list_mn)
        utils::log("[cleaner: tooltips] not cleaned: sticky tooltips of video windows (classes not found)\n");

    // DisplayObject.stage, read only on hook targets (InteractiveObjects, never anything else)
    avm::Multiname *stage_mn = m_game.m_const_pool->find_public("", "stage");
    if (!stage_mn)
        return disable(TOOLTIPS, "public 'stage' name not found");

    m_tooltips.control = control;
    m_tooltips.stage_mn = stage_mn;
    return ready(TOOLTIPS);
}

void LeakCleaner::prune_tooltips()
{
    auto &f = m_tooltips;
    if (!active(TOOLTIPS) || !m_game.m_main)
        return;
    if (!f.control && !resolve_tooltips())
        return;
    if (const char *why = prune_tooltip_list(f.lists[0]))
    {
        disable(TOOLTIPS, why);
        return;
    }
    TooltipList &sticky = f.lists[1];
    if (!sticky.list_mn || !installed())
        return;
    if (const char *why = prune_tooltip_list(sticky))
    {
        utils::log("[cleaner: tooltips] not cleaned: sticky tooltips of video windows ({})\n", why);
        sticky.list_mn = nullptr;
    }
}

// One pass over a list of hooks (an Array field of TooltipControl). nullptr, or why the list
// can't be cleaned.
const char *LeakCleaner::prune_tooltip_list(TooltipList &l)
{
    auto &f = m_tooltips;
    Atom list_atom = flash_stuff::get_property(f.control, l.list_mn);
    if (!is_object_atom(list_atom))
        return nullptr;
    auto *list = reinterpret_cast<avm::Array *>(avm::remove_kind(list_atom));
    if (!is_class(list, "Array") || !list->data
        || avm::get_block_header(list->data)->gc != m_game.m_gc)  // the storage must be a block of our GC
        return "the list isn't an Array";
    // dense storage: ListData { vtable, uint32 len, ..., Atom entries[] }
    const uint32_t dense_len = *reinterpret_cast<uint32_t *>(reinterpret_cast<uintptr_t>(list->data) + 8);
    const uint32_t listed = std::min(list->size, dense_len);

    // one walk: the hooks whose target left the stage, and the ones to keep
    std::vector<avm::ScriptObject *> stale;
    std::vector<Atom> keep;
    keep.reserve(listed);
    for (uint32_t i = 0; i < listed; i++)
    {
        const Atom hook_atom = (*list)[i];
        avm::ScriptObject *hook = as_object(hook_atom);
        avm::ScriptObject *target = nullptr;
        if (hook && is_class(hook, l.hook_class))   // e.g. a subclass: leave it alone
        {
            if (!l.get_target_index && !(l.get_target_index = method_of(hook, "getTargetObject")))
                return "getTargetObject not found";
            if (!l.suicide_index && !(l.suicide_index = method_of(hook, "suicide")))
                return "suicide not found";
            target = avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(hook->call(l.get_target_index)));
        }
        if (target && (!l.only_targets || derives_from(target->vtable->traits, l.only_targets)))
        {
            Atom stage = flash_stuff::get_property(target, f.stage_mn);
            if (stage == NULL_ATOM)
            {
                stale.push_back(hook);
                continue;
            }
            if (!is_object_atom(stage) || !is_class(as_object(stage), "Stage"))
                return "'stage' didn't read a Stage";
        }
        keep.push_back(hook_atom);
    }
    if (stale.empty())
        return nullptr;

    // What TooltipControl.removeToolTip(target) does for each, without its walk of the whole list
    // per target (thousands of hooks after the GUI is rebuilt): the hook's own suicide() (removes
    // its listeners from the target), then the list without them. Until the new list is set the
    // old one keeps all hooks alive; the new one is an Array of the same atoms, set through
    // setproperty (write barriers and reference counts included).
    for (avm::ScriptObject *hook : stale)
    {
        hook->call(l.suicide_index);
        if (!installed())
            return nullptr;
    }
    if (flash_stuff::get_property(f.control, l.list_mn) != list_atom || list->size != listed)
        return nullptr; // the game changed the list meanwhile: the next pass finds these hooks again
    auto *fresh = reinterpret_cast<avm::ScriptObject *>(
        flash_stuff::newarray(stale.front()->vtable->methods[l.get_target_index], uint32_t(keep.size()), keep.data()));
    if (!ours(fresh) || !is_class(fresh, "Array"))
        return nullptr;
    flash_stuff::set_property(f.control, l.list_mn, reinterpret_cast<Atom>(fresh) | 1);
    count(TOOLTIPS, stale.size());
    return nullptr;
}

// ---- ships ----

bool LeakCleaner::resolve_ships()
{
    avm::ScriptObject *screen = m_game.m_screen_manager;
    if (!ours(screen) || !is_class(screen, "ScreenManager"))
        return disable(SHIPS, "unexpected ScreenManager");
    m_ships.screen = screen;
    return ready(SHIPS);
}

void LeakCleaner::prune_ship_listeners()
{
    auto &f = m_ships;
    if (!active(SHIPS) || !m_game.m_main)
        return;
    if (!f.screen && !resolve_ships())
        return;

    // ScreenManager._map._lockManager.targetChanged.slots: the listener list (osflash SlotList)
    avm::ScriptObject *map = as_object(read_slot(f.screen, "_map"));
    if (!map || !is_class(map, "Map"))
        return;
    avm::ScriptObject *lock = as_object(read_slot(map, "_lockManager"));
    if (!lock || !is_class(lock, "LockManager"))
        return;
    avm::ScriptObject *signal = as_object(read_slot(lock, "targetChanged"));

    // collect first, remove after: Slot.remove() replaces the list. Until its own removal each
    // collected Slot stays in the signal's list, so the GC can't free it meanwhile.
    std::vector<avm::ScriptObject *> stale;
    for (avm::ScriptObject *slot : signal_slots(signal))
    {
        if (stale.size() >= 100)
            break;
        avm::MethodEnv *env = nullptr;
        avm::ScriptObject *display = slot_receiver(slot, &env);
        if (!display || !is_class(display, "ShipUpgradeDisplay"))
            continue; // another listener (lock displays, HealthInfoDisplay, ...)
        if (!f.handler_index && !(f.handler_index = method_of(display, "handleLockChanged")))
        {
            disable(SHIPS, "ShipUpgradeDisplay.handleLockChanged not found");
            return;
        }
        if (env != display->vtable->methods[f.handler_index])
            continue; // another method of the display
        avm::ScriptObject *trait = as_object(read_slot(display, "_trait"));
        avm::ScriptObject *owner = trait ? as_object(read_slot(trait, "_owner")) : nullptr;
        // MapEntity.deactivateEntity() (removed from the map) nulls _container
        if (owner && read_slot(owner, "_container") == NULL_ATOM)
            stale.push_back(slot);
    }
    if (stale.empty())
        return;

    if (!f.remove_index && !(f.remove_index = method_of(stale.front(), "remove")))
    {
        disable(SHIPS, "Slot.remove not found");
        return;
    }
    for (avm::ScriptObject *slot : stale)
        slot->call(f.remove_index);   // Slot.remove(): targetChanged.remove(listener)
    count(SHIPS, stale.size());
}

std::vector<avm::ScriptObject *> LeakCleaner::signal_slots(avm::ScriptObject *signal)
{
    std::vector<avm::ScriptObject *> slots;
    if (!signal || !ours(signal) || !is_class(signal, "Signal"))
        return slots;
    // Signal.slots: a linked list of SlotList nodes (head: the Slot, tail: the next node)
    uint32_t n = 0;
    for (avm::ScriptObject *node = as_object(read_slot(signal, "slots")); node && n < 20000; n++)
    {
        if (!is_class(node, "SlotList") || read_slot(node, "nonEmpty") != avm::TRUE)
            break; // SlotList.NIL ends the list
        avm::ScriptObject *slot = as_object(read_slot(node, "head"));
        node = as_object(read_slot(node, "tail"));
        if (slot && is_class(slot, "Slot"))
            slots.push_back(slot);
    }
    return slots;
}

avm::ScriptObject *LeakCleaner::slot_receiver(avm::ScriptObject *slot, avm::MethodEnv **env)
{
    return closure_receiver(as_object(read_slot(slot, "_listener")), env);
}

avm::ScriptObject *LeakCleaner::closure_receiver(avm::ScriptObject *closure, avm::MethodEnv **env)
{
    if (!closure || !is_class(closure, "MethodClosure"))
        return nullptr;
    // a bound method: its receiver, and the MethodEnv it calls
    const auto c = reinterpret_cast<uintptr_t>(closure);
    *env = *reinterpret_cast<avm::MethodEnv **>(c + offsets::closure_call_env);
    return as_object(*reinterpret_cast<Atom *>(c + offsets::closure_saved_this));
}

// ---- ships: 2D ----

// Once, on the first pass. Each half is optional: logged when not found, never disables ships.
void LeakCleaner::resolve_2d_ships()
{
    auto &f = m_ships2d;
    f.resolved = true;
    auto damage_counts = [this, &f]() -> const char *
    {
        const char *why = nullptr;
        avm::ScriptObject *damage = class_object("DamageEffect2D", &why);
        if (!damage)
            return why;
        if (!slot_name(damage, "shipDamageLookUp"))
            return "DamageEffect2D.shipDamageLookUp not found";
        avm::ScriptObject *dictionaries = class_object("DictionaryExtensions", &why);
        if (!dictionaries)
            return why;
        if (!(f.remove_key_index = method_of(dictionaries, "remove")))   // static
            return "DictionaryExtensions.remove not found";
        f.damage_class = damage;
        f.dictionaries = dictionaries;
        return nullptr;
    };
    if (const char *why = damage_counts())
        utils::log("[cleaner: ships] not cleaned: 2D damage counts ({})\n", why);

    auto hover_listeners = [this, &f]() -> const char *
    {
        const char *why = nullptr;
        avm::ScriptObject *settings = class_object("Settings", &why);
        if (!settings)
            return why;
        if (!slot_name(settings, "hoverShips"))
            return "Settings.hoverShips not found";
        if (m_layout.classes("Ship2D").size() != 1)
            return "Ship2D not found";
        f.settings = settings;
        return nullptr;
    };
    if (const char *why = hover_listeners())
        utils::log("[cleaner: ships] not cleaned: 2D hover listeners ({})\n", why);
}

// The keys of entities that left the map, out of DamageEffect2D.shipDamageLookUp (in the 3D
// client it stays empty)
void LeakCleaner::prune_damage_counts()
{
    auto &f = m_ships2d;
    if (!active(SHIPS) || !m_game.m_main)
        return;
    if (!f.resolved)
        resolve_2d_ships();
    if (!f.damage_class || !ours(f.damage_class) || !ours(f.dictionaries))
        return;

    avm::ScriptObject *lookup = as_object(read_slot(f.damage_class, "shipDamageLookUp"));
    std::vector<std::pair<Atom, Atom>> entries;
    if (!dictionary_entries(lookup, entries))
    {
        utils::log("[cleaner: ships] not cleaned: 2D damage counts (shipDamageLookUp isn't a Dictionary as expected)\n");
        f.damage_class = nullptr;
        return;
    }
    // collect first, remove after: until its removal each key stays in the Dictionary
    std::vector<Atom> stale;
    for (auto &[key, value] : entries)
    {
        if (stale.size() >= 500)
            break;
        avm::ScriptObject *entity = as_object(key);
        // MapEntity.deactivateEntity() (removed from the map) nulls _container. A clip still
        // counting on a removed key finds no count (null) and leaves it.
        if (entity && ours(entity) && read_slot(entity, "_container") == NULL_ATOM)
            stale.push_back(key);
    }
    for (Atom key : stale)
    {
        // DictionaryExtensions.remove(dict, key): the method's own code takes the typed Dictionary
        // as a pointer and the untyped key as an atom
        f.dictionaries->call(f.remove_key_index, lookup, key);
        if (!installed())
            return;
    }
    count(SHIPS, stale.size());
}

// The listeners of 2D ship views whose ship left the map, off Settings.hoverShips.changed (in the
// 3D client Ship3D removes its own)
void LeakCleaner::prune_hover_listeners()
{
    auto &f = m_ships2d;
    if (!active(SHIPS) || !f.settings || !ours(f.settings))
        return;
    avm::ScriptObject *hover = as_object(read_slot(f.settings, "hoverShips"));
    avm::ScriptObject *signal = hover && is_class(hover, "BindableBoolean") ? as_object(read_slot(hover, "changed")) : nullptr;
    if (!signal || !is_class(signal, "Signal"))
    {
        utils::log("[cleaner: ships] not cleaned: 2D hover listeners (unexpected Settings.hoverShips)\n");
        f.settings = nullptr;
        return;
    }

    // collect first, remove after (as for the HUD listeners)
    std::vector<avm::ScriptObject *> stale;
    for (avm::ScriptObject *slot : signal_slots(signal))
    {
        if (stale.size() >= 100)
            break;
        avm::MethodEnv *env = nullptr;
        avm::ScriptObject *view = slot_receiver(slot, &env);
        if (!view || !is_class(view, "Ship2D"))
            continue; // another listener
        if (!f.floating_index && !(f.floating_index = method_of(view, "updateFloating")))
        {
            utils::log("[cleaner: ships] not cleaned: 2D hover listeners (Ship2D.updateFloating not found)\n");
            f.settings = nullptr;
            return;
        }
        if (env != view->vtable->methods[f.floating_index])
            continue; // another method of the view
        // Ship2D.ship: its ShipDisplayTrait's owner
        avm::ScriptObject *trait = as_object(read_slot(view, "_trait"));
        avm::ScriptObject *ship = trait ? as_object(read_slot(trait, "_owner")) : nullptr;
        if (ship && read_slot(ship, "_container") == NULL_ATOM)
            stale.push_back(slot);
    }
    if (stale.empty())
        return;

    if (!m_ships.remove_index && !(m_ships.remove_index = method_of(stale.front(), "remove")))
    {
        utils::log("[cleaner: ships] not cleaned: 2D hover listeners (Slot.remove not found)\n");
        f.settings = nullptr;
        return;
    }
    for (avm::ScriptObject *slot : stale)
    {
        slot->call(m_ships.remove_index);   // Slot.remove(): hoverShips.changed.remove(listener)
        if (!installed())
            return;
    }
    count(SHIPS, stale.size());
}

// ---- tweens ----

bool LeakCleaner::resolve_tweens()
{
    const char *why = nullptr;
    avm::ScriptObject *cls = class_object("TweenLite", &why);
    if (!cls)
        return disable(TWEENS, why);

    // written for GreenSock 11's lists (SimpleTimeline, TimelineLite, masterList)
    Atom version = read_slot(cls, "version");
    if ((version & 7) != 7 || *reinterpret_cast<const double *>(version & ~Atom(7)) != 11.36)
        return disable(TWEENS, "unexpected GreenSock version");

    m_tween_lite = cls;
    const bool retired = hook_retired_tweens(&why);
    if (!retired)
        utils::log("[cleaner: tweens] not cleaned: finished tweens ({})\n", why);
    const bool assets = hook_asset_timelines(&why);
    if (!assets)
        utils::log("[cleaner: tweens] not cleaned: map asset timelines ({})\n", why);
    else if (!hook_background_views(&why))   // disposes views: their timelines go by the hook above
        utils::log("[cleaner: tweens] not cleaned: map background views ({})\n", why);
    return retired || assets ? ready(TWEENS)
                             : disable(TWEENS, "neither TweenLite.collectRetiredTweens nor StandartViewContainer.dispose found");
}

bool LeakCleaner::hook_retired_tweens(const char **why)
{
    avm::MethodEnv *env = hookable(m_tween_lite->vtable, "collectRetiredTweens", why);   // static
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *, uint32_t, uintptr_t *) { unlink_retired_tweens(); });
    return true;
}

bool LeakCleaner::hook_asset_timelines(const char **why)
{
    avm::VTable *container = instance_vtable("StandartViewContainer", why);
    if (!container)
        return false;
    avm::VTable *tween = instance_vtable("FactoryTween", why);
    if (!tween)
        return false;
    avm::VTable *timeline = instance_vtable("TimelineMax", why);
    if (!timeline)
        return false;
    if (!m_layout.member(container->traits, "_tweens", GameLayout::FIELD)
        || !m_layout.member(tween->traits, "_timeline", GameLayout::FIELD)
        || !m_layout.member(timeline->traits, "kill", GameLayout::METHOD)
        || !m_layout.member(timeline->traits, "gc", GameLayout::FIELD))
    {
        *why = "StandartViewContainer, FactoryTween or TimelineMax members not found";
        return false;
    }
    avm::MethodEnv *env = hookable(container, "dispose", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *container, uint32_t, uintptr_t *) { kill_asset_timelines(container); });
    return true;
}

bool LeakCleaner::hook_background_views(const char **why)
{
    avm::VTable *element = instance_vtable("UberBackgroundElement2D", why);
    if (!element)
        return false;
    if (!m_layout.member(element->traits, "_descriptor", GameLayout::FIELD))
    {
        *why = "UberBackgroundElement2D._descriptor not found";
        return false;
    }
    avm::MethodEnv *env = hookable(element, "unloadView", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *element, uint32_t, uintptr_t *) { dispose_background_view(element); });
    return true;
}

// Runs before UberBackgroundElement2D.unloadView() (the element is disposed: its map asset left or
// the map reloaded, at a map change or a revive; or background quality turned it off): dispose the
// view it loaded, which unloadView() only takes off the screen. Its StandartViewContainer.dispose()
// kills the view tweens, and the hook above its looping timelines. A later loadView() asks for a
// new view.
void LeakCleaner::dispose_background_view(avm::ScriptObject *element)
{
    if (!active(TWEENS) || !ours(element) || !is_class(element, "UberBackgroundElement2D"))
        return;
    avm::ScriptObject *container = as_object(read_slot(element, "_descriptor"));
    if (!container || !ours(container) || !is_class(container, "StandartViewContainer"))
        return;
    const uint32_t dispose = method_of(container, "dispose");
    if (!dispose)
        return;
    write_slot(element, "_descriptor", NULL_ATOM);   // first: disposed once, also if unloadView() runs again
    container->call(dispose);
}

// Runs before StandartViewContainer.dispose() (a 2D map asset leaves): kill the timelines of its
// FactoryTweens, as FactoryTween.reset() does. dispose() kills only the tweens of the views and
// drops its FactoryTweens; their timelines (repeat -1 for looping animations) stay in the root
// timeline, played every frame, for good.
void LeakCleaner::kill_asset_timelines(avm::ScriptObject *container)
{
    if (!active(TWEENS) || !ours(container) || !is_class(container, "StandartViewContainer"))
        return;
    size_t killed = 0;
    for (avm::ScriptObject *tween : vector_objects(as_object(read_slot(container, "_tweens"))))
    {
        if (!ours(tween) || !is_class(tween, "FactoryTween"))
            continue;
        avm::ScriptObject *timeline = as_object(read_slot(tween, "_timeline"));
        if (!timeline || !ours(timeline) || !is_class(timeline, "TimelineMax") || read_slot(timeline, "gc") == avm::TRUE)
            continue; // none, or already killed
        const uint32_t kill = method_of(timeline, "kill");
        if (!kill)
            break;
        timeline->call(kill);   // TweenCore.kill(): setEnabled(false), out of its parent timeline
        if (!installed())
            return;
        killed++;
    }
    count(TWEENS, killed);
}

void LeakCleaner::unlink_retired_tweens()
{
    if (!active(TWEENS) || !m_tween_lite)
        return;

    // TweenLite.masterList: a strong Dictionary, target -> Array of its tweens. Finished tweens
    // stay in it until collectRetiredTweens (the call we run before) takes them out.
    std::vector<avm::ScriptObject *> lists;
    if (!dictionary_values(as_object(read_slot(m_tween_lite, "masterList")), lists))
    {
        disable(TWEENS, "unexpected TweenLite.masterList");
        return;
    }
    std::vector<avm::ScriptObject *> todo;
    for (avm::ScriptObject *value : lists)
    {
        auto *list = reinterpret_cast<avm::Array *>(value);
        if (!is_class(list, "Array") || !list->data || avm::get_block_header(list->data)->gc != m_game.m_gc)
            continue;
        // dense storage: ListData { vtable, uint32 len, ..., Atom entries[] }
        const uint32_t dense_len = *reinterpret_cast<uint32_t *>(reinterpret_cast<uintptr_t>(list->data) + 8);
        for (uint32_t j = 0, n = std::min(list->size, dense_len); j < n; j++)
        {
            if (avm::ScriptObject *tween = as_object((*list)[j]))
                todo.push_back(tween);
        }
    }

    // 1) find the finished tweens (gc) out of their timeline's list, then the finished tweens
    // their old links lead to. A tween whose timeline is disabled stays in its list (the
    // timeline links it back when enabled): leave those alone. Nothing changes meanwhile.
    std::vector<avm::ScriptObject *> found;
    std::unordered_set<avm::ScriptObject *> seen;
    while (!todo.empty() && found.size() < 50000)
    {
        avm::ScriptObject *tween = todo.back();
        todo.pop_back();
        if (!seen.insert(tween).second || !ours(tween))
            continue;
        if (read_slot(tween, "gc") != avm::TRUE)
            continue; // in a timeline's list (or not a tween): its links are live
        avm::ScriptObject *timeline = as_object(read_slot(tween, "timeline"));
        if (timeline && read_slot(timeline, "gc") == avm::TRUE)
            continue;
        avm::ScriptObject *next = as_object(read_slot(tween, "nextNode"));
        avm::ScriptObject *prev = as_object(read_slot(tween, "prevNode"));
        if (!next && !prev)
            continue;
        found.push_back(tween);
        if (next)
            todo.push_back(next);
        if (prev)
            todo.push_back(prev);
    }

    // 2) clear their links, last found first: a tween found through another one's link is
    // cleared while that link still keeps it alive (setproperty updates reference counts)
    for (auto it = found.rbegin(); it != found.rend(); ++it)
    {
        write_slot(*it, "nextNode", NULL_ATOM);
        write_slot(*it, "prevNode", NULL_ATOM);
    }
    count(TWEENS, found.size());
}

// ---- ships: views ----

// The views of ships (the dead ships resolve on their first prune): ship views and warning
// views, each optional. Never disables the part.
bool LeakCleaner::resolve_views()
{
    const char *why = nullptr;
    if (!hook_ship_views(&why))
        utils::log("[cleaner: ships] not cleaned: ship views ({})\n", why);
    if (!hook_alert_views(&why))
        utils::log("[cleaner: ships] not cleaned: warning views ({})\n", why);
    if (!hook_scatter_lasers(&why))
        utils::log("[cleaner: ships] not cleaned: scatter laser listeners ({})\n", why);
    if (!hook_hud_trait_views(&why))
        utils::log("[cleaner: ships] not cleaned: locator gear views ({})\n", why);
    return true;
}

bool LeakCleaner::hook_ship_views(const char **why)
{
    avm::VTable *ivtable = instance_vtable("PrefabView3D", why);   // PrefabView3D and ShipView3D use it
    if (!ivtable)
        return false;
    const GameLayout::Binding *handler = m_layout.member(ivtable->traits, "handleAnimPlaybackComplete", GameLayout::METHOD);
    if (!handler)
    {
        *why = "PrefabView3D.handleAnimPlaybackComplete not found";
        return false;
    }
    avm::ScriptObject *events = class_object("AnimationStateEvent", why);
    if (!events)
        return false;
    if ((read_slot(events, "PLAYBACK_COMPLETE") & 7) != 2)   // kStringType
    {
        *why = "AnimationStateEvent.PLAYBACK_COMPLETE isn't a String";
        return false;
    }
    avm::MethodEnv *env = hookable(ivtable, "dispose", why);
    if (!env)
        return false;

    m_views.handler_mn = handler->name;
    m_views.event_class = events;
    hook_before(env, [this](avm::ScriptObject *view, uint32_t, uintptr_t *) { release_view_listeners(view); });
    return true;
}

// Runs before PrefabView3D.dispose() (which drops the view's animators)
void LeakCleaner::release_view_listeners(avm::ScriptObject *view)
{
    auto &f = m_views;
    if (!active(SHIPS) || !f.handler_mn || !ours(view))
        return;

    Atom type = read_slot(f.event_class, "PLAYBACK_COMPLETE");
    if ((type & 7) != 2)
        return;
    std::vector<avm::ScriptObject *> nodes;
    for (avm::ScriptObject *animator : vector_objects(as_object(read_slot(view, "_animators"))))
    {
        avm::ScriptObject *set = as_object(read_slot(animator, "_animationSet"));
        if (set)
        {
            for (avm::ScriptObject *node : vector_objects(as_object(read_slot(set, "_animations"))))
                nodes.push_back(node);
        }
    }
    if (nodes.empty())
        return;

    // this.handleAnimPlaybackComplete, as playAnimation() registered it (closures of the same
    // method and object are the same listener)
    Atom handler = flash_stuff::get_property(view, f.handler_mn);
    if (!is_object_atom(handler))
        return;
    for (avm::ScriptObject *node : nodes)
    {
        uint32_t remove = method_of(node, "removeEventListener");
        if (remove)   // EventDispatcher.removeEventListener(type, listener); absent: nothing happens
            node->call(remove, type & ~Atom(7), handler & ~Atom(7));
    }
    count(SHIPS, 1);
}

bool LeakCleaner::hook_alert_views(const char **why)
{
    avm::VTable *ivtable = instance_vtable("AlertEffect2D", why);
    if (!ivtable)
        return false;
    avm::ScriptObject *utils_class = class_object("MovieClipUtils", why);
    if (!utils_class)
        return false;
    m_views.remove_index = method_of(utils_class, "removeDisplayObject");   // static
    if (!m_views.remove_index)
    {
        *why = "MovieClipUtils.removeDisplayObject not found";
        return false;
    }
    m_views.clip_utils = utils_class;
    avm::MethodEnv *env = hookable(ivtable, "disposeView", why);
    if (!env)
        return false;
    // Before AlertEffect2D.disposeView(): the rest of it (text listener off, the text's fade out,
    // the warning loop killed) works the same on the view off the HUD; the text goes at once.
    hook_before(env, [this](avm::ScriptObject *view, uint32_t, uintptr_t *)
    {
        if (!active(SHIPS) || !ours(view) || !is_class(view, "AlertEffect2D") || !ours(m_views.clip_utils))
            return;
        m_views.clip_utils->call(m_views.remove_index, view);
        count(SHIPS, 1);
    });
    return true;
}

bool LeakCleaner::hook_scatter_lasers(const char **why)
{
    avm::VTable *ivtable = instance_vtable("ScatterLaserEffect3D", why);
    if (!ivtable)
        return false;
    if (!m_layout.member(ivtable->traits, "handleQualityChanged", GameLayout::METHOD))
    {
        *why = "ScatterLaserEffect3D.handleQualityChanged not found";
        return false;
    }
    avm::ScriptObject *settings = class_object("Settings3D", why);
    if (!settings)
        return false;
    if (!slot_name(settings, "effects"))
    {
        *why = "Settings3D.effects not found";
        return false;
    }
    avm::VTable *bindable = instance_vtable("BindableSettings", why);
    if (!bindable)
        return false;
    if (!m_layout.member(bindable->traits, "max", GameLayout::FIELD))
    {
        *why = "BindableSettings.max not found";
        return false;
    }
    avm::MethodEnv *env = hookable(ivtable, "disposeView", why);
    if (!env)
        return false;
    m_views.settings3d = settings;
    hook_before(env, [this](avm::ScriptObject *effect, uint32_t, uintptr_t *) { release_scatter_listener(effect); });
    return true;
}

// Runs before ScatterLaserEffect3D.disposeView() (also called by its own handleQualityChanged,
// and again when the effect ends: the second time finds nothing)
void LeakCleaner::release_scatter_listener(avm::ScriptObject *effect)
{
    auto &f = m_views;
    if (!active(SHIPS) || !f.settings3d || !ours(f.settings3d) || !ours(effect) || !is_class(effect, "ScatterLaserEffect3D"))
        return;
    // Settings3D.effects.max.changed (a BindableSettings' BindableBoolean)
    avm::ScriptObject *effects = as_object(read_slot(f.settings3d, "effects"));
    avm::ScriptObject *max = effects && is_class(effects, "BindableSettings") ? as_object(read_slot(effects, "max")) : nullptr;
    avm::ScriptObject *signal = max && is_class(max, "BindableBoolean") ? as_object(read_slot(max, "changed")) : nullptr;
    if (!signal || !is_class(signal, "Signal"))
        return;
    if (!f.quality_index && !(f.quality_index = method_of(effect, "handleQualityChanged")))
        return;
    for (avm::ScriptObject *slot : signal_slots(signal))
    {
        avm::MethodEnv *env = nullptr;
        if (slot_receiver(slot, &env) != effect || env != effect->vtable->methods[f.quality_index])
            continue; // another listener (MapView3D, other effects)
        if (!m_ships.remove_index && !(m_ships.remove_index = method_of(slot, "remove")))
            return;
        slot->call(m_ships.remove_index);   // Slot.remove(): effects.max.changed.remove(listener)
        count(SHIPS, 1);
        return;   // added once (the constructor)
    }
}

bool LeakCleaner::hook_hud_trait_views(const char **why)
{
    avm::VTable *hud = instance_vtable("ShipHUD", why);
    if (!hud)
        return false;
    if (!m_layout.member(hud->traits, "_trait2view", GameLayout::FIELD) || !m_layout.member(hud->traits, "_entity", GameLayout::FIELD))
    {
        *why = "ShipHUD._trait2view or _entity not found";
        return false;
    }
    avm::VTable *entity = instance_vtable("MapEntity", why);
    if (!entity)
        return false;
    if (!m_layout.member(entity->traits, "_traits", GameLayout::FIELD))
    {
        *why = "EntityTraitContainer._traits not found";
        return false;
    }
    avm::ScriptObject *dictionaries = class_object("DictionaryExtensions", why);
    if (!dictionaries)
        return false;
    const uint32_t remove = method_of(dictionaries, "remove");   // static
    if (!remove)
    {
        *why = "DictionaryExtensions.remove not found";
        return false;
    }
    avm::MethodEnv *env = hookable(hud, "traitAdded", why);
    if (!env)
        return false;
    m_views.dictionaries = dictionaries;
    m_views.remove_key_index = remove;
    hook_before(env, [this](avm::ScriptObject *hud, uint32_t, uintptr_t *) { drop_removed_trait_views(hud); });
    return true;
}

// Runs before ShipHUD.traitAdded() (the new trait is in the ship's list already): delete the keys
// of the traits taken off the ship since the last one, whose views traitRemoved() took off the HUD
// and disposed. A trait added back is in the list again: traitAdded() gives it a new view.
void LeakCleaner::drop_removed_trait_views(avm::ScriptObject *hud)
{
    auto &f = m_views;
    if (!active(SHIPS) || !f.dictionaries || !ours(f.dictionaries) || !ours(hud) || !is_class(hud, "ShipHUD"))
        return;
    avm::ScriptObject *views = as_object(read_slot(hud, "_trait2view"));
    std::vector<std::pair<Atom, Atom>> entries;
    if (!dictionary_entries(views, entries) || entries.empty())
        return;   // the HUDs of other ships: never a view
    avm::ScriptObject *entity = as_object(read_slot(hud, "_entity"));
    std::vector<Atom> list;
    if (!entity || !ours(entity) || !vector_atoms(as_object(read_slot(entity, "_traits")), list))
        return;   // without the ship's list no key can be told removed
    std::unordered_set<avm::ScriptObject *> on_ship;
    for (Atom a : list)
    {
        if (avm::ScriptObject *trait = as_object(a))
            on_ship.insert(trait);
    }

    // collect first, remove after: until its removal each key stays in the Dictionary
    std::vector<Atom> stale;
    for (auto &[key, view] : entries)
    {
        if (stale.size() >= 200)
            break;
        avm::ScriptObject *trait = as_object(key);
        // a trait of this ship (EntityTraitBase._owner stays set after its removal) that left it
        if (trait && ours(trait) && !on_ship.count(trait) && as_object(read_slot(trait, "_owner")) == entity)
            stale.push_back(key);
    }
    for (Atom key : stale)
    {
        // DictionaryExtensions.remove(dict, key), as for the 2D damage counts
        f.dictionaries->call(f.remove_key_index, views, key);
        if (!installed())
            return;
    }
    count(SHIPS, stale.size());
}

// ---- materials ----

bool LeakCleaner::resolve_materials()
{
    return hook_classes(MATERIALS, { { "PrefabMaterialManager", "dispose" } }, { "_materialPrototype", "_disposed" },
                        [this](avm::ScriptObject *manager, uint32_t, uintptr_t *)
    {
        dispose_material_prototype(manager);
    });
}

// Runs before PrefabMaterialManager.dispose() (which drops _materialPrototype)
void LeakCleaner::dispose_material_prototype(avm::ScriptObject *manager)
{
    if (!active(MATERIALS) || !ours(manager))
        return;
    if (read_slot(manager, "_disposed") != avm::FALSE)
        return; // disposed before: dispose() returns right away
    avm::ScriptObject *prototype = as_object(read_slot(manager, "_materialPrototype"));
    if (!prototype)
        return;
    uint32_t dispose = method_of(prototype, "dispose");
    if (!dispose)
        return;
    prototype->call(dispose);   // the material's own dispose(): leaves the Settings3D signals
    count(MATERIALS, 1);
}

// ---- markers ----

// Out of range markers (and their empty containers) and heat seeking rocket markers: either one
// is cleaned without the other
bool LeakCleaner::resolve_markers()
{
    // private
    const bool out_of_range = hook_classes(MARKERS, { { "OutOfRangeEffect3D", "removeAndCount" } }, {},
                                           [this](avm::ScriptObject *, uint32_t argc, uintptr_t *argv)
    {
        if (argc >= 1)   // removeAndCount(mesh, type)
            dispose_marker(avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])));
    }, true);
    // empty containers: optional, the markers are cleaned without it
    const char *why = nullptr;
    if (out_of_range && !hook_empty_limiters(&why))
        utils::log("[cleaner: markers] not cleaned: empty containers ({})\n", why);
    // three unrelated classes with the same code
    const bool rockets = hook_classes(MARKERS, { { "Rocket3D", "disposeThis" }, { "BezierRocket3D", "disposeThis" },
                                                 { "TripleBezierRocket3D", "disposeThis" } },
                                      { "_heatSeekingMesh" }, [this](avm::ScriptObject *rocket, uint32_t, uintptr_t *)
    {
        dispose_rocket_marker(rocket);
    }, true);
    return out_of_range || rockets ? ready(MARKERS) : disable(MARKERS, "no marker class found");
}

// Runs before OutOfRangeEffect3D.removeAndCount(mesh): Mesh.dispose() takes it off its parent (what
// removeAndCount would do) and unregisters it from the shared geometry and material
void LeakCleaner::dispose_marker(avm::ScriptObject *mesh)
{
    if (!active(MARKERS) || !ours(mesh) || !is_class(mesh, "Mesh"))
        return;
    uint32_t dispose = method_of(mesh, "dispose");
    if (!dispose)
        return;
    mesh->call(dispose);
    count(MARKERS, 1);
}

bool LeakCleaner::hook_empty_limiters(const char **why)
{
    avm::VTable *view = instance_vtable("MapView3D", why);
    if (!view)
        return false;
    avm::VTable *effect = instance_vtable("OutOfRangeEffect3D", why);
    if (!effect)
        return false;
    if (!m_layout.member(view->traits, "_updatables", GameLayout::FIELD)
        || !m_layout.member(effect->traits, "_limiterParent", GameLayout::FIELD))
    {
        *why = "MapView3D or OutOfRangeEffect3D members not found";
        return false;
    }
    avm::MethodEnv *env = hookable(view, "load", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *view, uint32_t, uintptr_t *)
    {
        drop_empty_limiters(view);
    });
    return true;
}

// Runs before MapView3D.load(map), which drops every updatable (an out of range effect isn't
// disposable, it's just dropped)
void LeakCleaner::drop_empty_limiters(avm::ScriptObject *view)
{
    if (!active(MARKERS) || !ours(view) || !is_class(view, "MapView3D"))
        return;
    for (avm::ScriptObject *effect : vector_objects(as_object(read_slot(view, "_updatables"))))
    {
        if (!installed())
            return;
        // a container with a marker on it goes with that marker's removeAndCount()
        avm::ScriptObject *limiter = empty_limiter(effect);
        if (!limiter)
            continue;
        // ObjectContainer3D.dispose() only takes it off its parent; a marker still due (33 or 660 ms
        // after the effect began) goes on the detached container and its removeAndCount() still runs
        if (uint32_t dispose = method_of(limiter, "dispose"))
        {
            limiter->call(dispose);
            count(MARKERS, 1);
        }
    }
}

// The marker container of an out of range effect if it holds no marker, else nullptr
avm::ScriptObject *LeakCleaner::empty_limiter(avm::ScriptObject *effect)
{
    if (!ours(effect) || !is_class(effect, "OutOfRangeEffect3D"))
        return nullptr;
    avm::ScriptObject *limiter = as_object(read_slot(effect, "_limiterParent"));
    avm::ScriptObject *children = ours(limiter) ? as_object(read_slot(limiter, "_children")) : nullptr;
    if (!ours(children) || !vector_objects(children).empty()
        || memory::read<uint32_t>(reinterpret_cast<uintptr_t>(children) + offsets::vector_length) != 0)
        return nullptr;
    return limiter;
}

// The out of range effects whose marker container was empty at the last pass too: off the map
// view's updatables (MapView3D.removeUpdatable(), what the last removeAndCount() does), container
// disposed (off the game world)
void LeakCleaner::prune_range_effects()
{
    auto &f = m_range_effects;
    if (f.off || !active(MARKERS) || !m_game.m_main)
        return;
    avm::ScriptObject *screen = m_game.m_screen_manager;
    if (!ours(screen) || !is_class(screen, "ScreenManager"))
        return;
    auto off = [&f](const char *why)
    {
        utils::log("[cleaner: markers] not cleaned: out of range effects on one map ({})\n", why);
        f.off = true;
        f.seen.clear();
    };
    if (!f.resolved)
    {
        f.resolved = true;
        if (m_layout.classes("OutOfRangeEffect3D").size() != 1)
            return off("OutOfRangeEffect3D not found");
        if (!m_layout.member(screen->vtable->traits, "_mapView", GameLayout::FIELD))
            return off("ScreenManager._mapView not found");
        const char *why = nullptr;
        avm::VTable *outer = instance_vtable("DarkOrbitMapView3D", &why);
        if (!outer)
            return off(why);
        if (!m_layout.member(outer->traits, "_map", GameLayout::FIELD))
            return off("DarkOrbitMapView3D._map not found");
    }
    // ScreenManager._mapView: DarkOrbitMapView3D, its _map the MapView3D (DarkOrbitMapView2D in the
    // 2D client: nothing to do). A new map starts over: MapView3D.load() drops the updatables, and an
    // effect freed since may share its address with a new one.
    avm::ScriptObject *outer = as_object(read_slot(screen, "_mapView"));
    avm::ScriptObject *map = as_object(read_slot(screen, "_map"));
    if (!ours(outer) || !is_class(outer, "DarkOrbitMapView3D"))
    {
        f.seen.clear();
        return;
    }
    avm::ScriptObject *view = as_object(read_slot(outer, "_map"));
    if (!ours(view))
    {
        f.seen.clear();
        return;   // before the first map
    }
    if (!is_class(view, "MapView3D"))
        return off("DarkOrbitMapView3D._map is no MapView3D");
    if (map != f.map)
        f.seen.clear();
    f.map = map;

    // An effect still on the updatables 15 s after it was seen with an empty container got no marker
    // since (its markers come 0, 33 and 660 ms after it starts, each leaves 2 s later, and the last
    // to leave takes the effect off): nothing will take it off
    std::unordered_set<avm::ScriptObject *> now;
    std::vector<std::pair<avm::ScriptObject *, avm::ScriptObject *>> stale;   // effect, its container
    for (avm::ScriptObject *effect : vector_objects(as_object(read_slot(view, "_updatables"))))
    {
        avm::ScriptObject *limiter = empty_limiter(effect);
        if (!limiter)
            continue;
        if (f.seen.count(effect) && stale.size() < 200)
            stale.emplace_back(effect, limiter);
        else
            now.insert(effect);
    }
    f.seen = std::move(now);
    if (stale.empty())
        return;

    if (!f.remove_index && !(f.remove_index = method_of(view, "removeUpdatable")))
        return off("MapView3D.removeUpdatable not found");
    for (const auto &[effect, limiter] : stale)
    {
        view->call(f.remove_index, effect);   // a typed parameter (IUpdatable): the object itself
        if (!installed())
            return;
        // ObjectContainer3D.dispose() only takes it off its parent (the game world)
        if (uint32_t dispose = method_of(limiter, "dispose"))
        {
            limiter->call(dispose);
            if (!installed())
                return;
        }
    }
    count(MARKERS, stale.size());
}

// ---- markers: 2D views ----

// The out of range views on the hero's position.changed at the last pass too: disposeView()
void LeakCleaner::prune_range_views()
{
    auto &f = m_range_views;
    if (f.off || !active(MARKERS) || !m_game.m_main)
        return;
    avm::ScriptObject *screen = m_game.m_screen_manager;
    if (!ours(screen) || !is_class(screen, "ScreenManager"))
        return;
    avm::ScriptObject *map = as_object(read_slot(screen, "_map"));
    if (!map || !is_class(map, "Map"))
        return;
    auto off = [&f](const char *why)
    {
        utils::log("[cleaner: markers] not cleaned: 2D out of range views ({})\n", why);
        f.off = true;
        f.seen.clear();
    };
    if (!f.resolved)
    {
        f.resolved = true;
        const GameLayout::Binding *hero = m_layout.member(map->vtable->traits, "hero", GameLayout::GETTER);
        if (!hero || !hero->name)
            return off("Map.hero not found");
        if (m_layout.classes("OutOfRangeEffect2D").size() != 1)
            return off("OutOfRangeEffect2D not found");
        f.hero_mn = hero->name;
    }

    // Map.hero (getEntityById(Hero.userID): null between maps). A new hero (map change) starts over.
    avm::ScriptObject *hero = as_object(flash_stuff::get_property(map, f.hero_mn));
    if (!installed())
        return;
    if (hero != f.hero)
        f.seen.clear();
    f.hero = hero;
    avm::ScriptObject *position = hero && ours(hero) ? as_object(read_slot(hero, "_position")) : nullptr;
    avm::ScriptObject *signal = position && is_class(position, "BindablePointLite") ? as_object(read_slot(position, "changed")) : nullptr;
    if (!signal)
        return;

    std::unordered_set<avm::ScriptObject *> now;
    std::vector<avm::ScriptObject *> stale;
    for (avm::ScriptObject *slot : signal_slots(signal))
    {
        avm::MethodEnv *env = nullptr;
        avm::ScriptObject *view = slot_receiver(slot, &env);
        if (!view || !is_class(view, "OutOfRangeEffect2D"))
            continue; // the hero's own views, other effects
        if (!f.handler_index && !(f.handler_index = method_of(view, "handlePositionChanged")))
            return off("handlePositionChanged not found");
        if (env != view->vtable->methods[f.handler_index])
            continue;
        if (f.seen.count(view) && stale.size() < 200)
            stale.push_back(view);
        else
            now.insert(view);
    }
    f.seen = std::move(now);
    if (stale.empty())
        return;

    if (!f.dispose_index && !(f.dispose_index = method_of(stale.front(), "disposeView")))
        return off("disposeView not found");
    // collected first: until its own disposeView() each view stays on the signal
    for (avm::ScriptObject *view : stale)
    {
        // AbstractMapObjectEffect2D.disposeView(): off the hero's signal, then off the effects layer
        view->call(f.dispose_index);
        if (!installed())
            return;
    }
    count(MARKERS, stale.size());
}

// ---- lights ----

bool LeakCleaner::resolve_lights()
{
    const char *why = nullptr;
    avm::VTable *ivtable = instance_vtable("MultiPassMaterialBase", &why);
    if (!ivtable)
        return disable(LIGHTS, why);
    const GameLayout::Binding *setter = m_layout.member(ivtable->traits, "lightPicker", GameLayout::SETTER);
    if (!setter || !m_layout.member(ivtable->traits, "_lightPicker", GameLayout::FIELD))
        return disable(LIGHTS, "MultiPassMaterialBase.lightPicker not found");
    // MaterialBase.dispose(), inherited (the entity materials reach it through super.dispose())
    avm::MethodEnv *env = hookable(ivtable, "dispose", &why);
    if (!env)
        return disable(LIGHTS, why);

    m_lights.multi_pass = ivtable->traits;
    m_lights.setter_mn = setter->name;
    // the effects pass of multi-pass materials: optional, their own light picker is cleaned without it
    m_lights.effects_pass = m_layout.member(ivtable->traits, "_effectsPass", GameLayout::FIELD) != nullptr;
    if (!m_lights.effects_pass)
        utils::log("[cleaner: lights] not cleaned: MultiPassMaterialBase effects pass (field not found)\n");

    // single-pass materials: the multi-pass ones are cleaned without them
    const auto &single = m_layout.classes("SinglePassMaterialBase");
    if (single.size() == 1 && m_layout.member(single[0], "_screenPass", GameLayout::FIELD)
        && m_layout.member(single[0], "_passes", GameLayout::FIELD))
        m_lights.single_pass = single[0];
    else
        utils::log("[cleaner: lights] not cleaned: SinglePassMaterialBase: {}\n",
                   single.size() == 1 ? "fields not found" : "class not found");

    hook_before(env, [this](avm::ScriptObject *material, uint32_t, uintptr_t *) { release_light_listener(material); });
    // removed shader methods: optional, disposed materials are cleaned without it
    if (!hook_removed_method_passes(&why))
        utils::log("[cleaner: lights] not cleaned: removed shader methods ({})\n", why);
    // dropped particle templates: optional too
    if (!hook_dropped_particle_templates(&why))
        utils::log("[cleaner: lights] not cleaned: dropped particle templates ({})\n", why);
    return ready(LIGHTS);
}

bool LeakCleaner::hook_removed_method_passes(const char **why)
{
    avm::VTable *setup = instance_vtable("ShaderMethodSetup", why);
    if (!setup)
        return false;
    const auto &pass = m_layout.classes("MaterialPassBase");
    const auto &method = m_layout.classes("ShadingMethodBase");
    const GameLayout::Binding *setter = pass.size() == 1 ? m_layout.member(pass[0], "lightPicker", GameLayout::SETTER) : nullptr;
    if (!setter || !m_layout.member(pass[0], "_lightPicker", GameLayout::FIELD))
    {
        *why = "MaterialPassBase.lightPicker not found";
        return false;
    }
    if (method.size() != 1 || !m_layout.member(method[0], "_passes", GameLayout::FIELD))
    {
        *why = "ShadingMethodBase._passes not found";
        return false;
    }
    avm::MethodEnv *env = hookable(setup, "removeMethod", why);
    if (!env)
        return false;
    m_lights.pass_setter_mn = setter->name;
    hook_before(env, [this](avm::ScriptObject *, uint32_t argc, uintptr_t *argv)
    {
        if (argc >= 1)   // removeMethod(method): a typed argument, a pointer
            release_method_passes(avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])));
    });
    return true;
}

// Runs before ShaderMethodSetup.removeMethod(method), the one way a shader method leaves a material
// (single-pass screen pass, multi-pass effects pass). The method's own passes (an outline's
// OutlinePass) got the light picker when the shader was compiled; the compiled pass only rebuilds
// its list without them, so they stay registered on the shared light picker with their material.
// pass.lightPicker = null removes the listener; a method added again gets the light picker again.
void LeakCleaner::release_method_passes(avm::ScriptObject *method)
{
    if (!active(LIGHTS) || !ours(method) || !m_lights.pass_setter_mn)
        return;
    for (avm::ScriptObject *pass : vector_objects(as_object(read_slot(method, "_passes"))))
    {
        if (!installed())
            return;
        if (!ours(pass) || !is_object_atom(read_slot(pass, "_lightPicker")))
            continue;
        flash_stuff::set_property(pass, m_lights.pass_setter_mn, NULL_ATOM);
        count(LIGHTS, 1);
    }
}

// Runs before MaterialBase.dispose() (any material)
void LeakCleaner::release_light_listener(avm::ScriptObject *material)
{
    auto &f = m_lights;
    if (!active(LIGHTS) || !f.setter_mn || !ours(material))
        return;
    avm::Traits *traits = material->vtable->traits;
    if (derives_from(traits, f.multi_pass))
    {
        bool any = false;
        if (is_object_atom(read_slot(material, "_lightPicker")))
        {
            // material.lightPicker = null: the (most derived) setter removes its light picker listener
            flash_stuff::set_property(material, f.setter_mn, NULL_ATOM);
            any = true;
        }
        // the effects pass' method passes (x-ray materials: the outline pass)
        if (f.effects_pass && installed() && dispose_method_passes(material, "_effectsPass"))
            any = true;
        if (any)
            count(LIGHTS, 1);
    }
    else if (derives_from(traits, f.single_pass) && dispose_method_passes(material, "_screenPass"))
        count(LIGHTS, 1);
}

// The method passes of a material's compiled pass (a single-pass material's screen pass, a
// multi-pass material's effects pass) that are not in the material's own pass list
// (MaterialBase.dispose() disposes those): their dispose() removes the light picker listener, as
// MaterialBase.dispose() would have done
bool LeakCleaner::dispose_method_passes(avm::ScriptObject *material, const char *pass_field)
{
    avm::ScriptObject *screen = as_object(read_slot(material, pass_field));
    if (!ours(screen))
        return false;
    const auto passes = vector_objects(as_object(read_slot(screen, "_passes")));
    if (passes.empty())
        return false;
    const auto own = vector_objects(as_object(read_slot(material, "_passes")));
    bool any = false;
    for (avm::ScriptObject *pass : passes)
    {
        // a method's pass belongs to the material that compiled it last: only this one's
        if (!ours(pass) || std::find(own.begin(), own.end(), pass) != own.end()
            || as_object(read_slot(pass, "_material")) != material)
            continue;
        if (!installed())
            break;
        if (uint32_t dispose = method_of(pass, "dispose"))
        {
            pass->call(dispose);
            any = true;
        }
    }
    return any;
}

bool LeakCleaner::hook_dropped_particle_templates(const char **why)
{
    avm::VTable *loader = instance_vtable("ParticlesLoader", why);
    if (!loader)
        return false;
    if (!m_layout.member(loader->traits, "_loaders", GameLayout::FIELD))
    {
        *why = "ParticlesLoader._loaders not found";
        return false;
    }
    if (m_layout.classes("Loader3D").size() != 1)
    {
        *why = "Loader3D not found";
        return false;
    }
    for (const char *field : { "_children", "_material", "_owners", "_parentMesh" })
    {
        if (!m_layout.known(field, GameLayout::FIELD))
        {
            *why = "a template field not found (ObjectContainer3D._children, Mesh._material, "
                   "MaterialBase._owners, SubMesh._parentMesh)";
            return false;
        }
    }
    avm::MethodEnv *env = hookable(loader, "reset", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *loader, uint32_t argc, uintptr_t *argv)
    {
        // reset(lifetime:uint): a typed argument comes as the method takes it, a 32-bit number
        if (argc >= 1)
            release_dropped_templates(loader, static_cast<uint32_t>(argv[1]));
    });
    return true;
}

// Runs before ParticlesLoader.reset(lifetime) (World3D.reset(), at every map load: each revive on
// the same map too). reset() drops the cache entries (_loaders: url -> { loader, promise, url,
// lifetime }) of that lifetime or shorter; updateMaterials() gave the shared particle light picker
// to their templates' light meshes, and nothing takes it back: the picker's listeners keep each
// dropped template for the session. material.lightPicker = null (its setter removes the passes'
// listeners), as dispose() would; the template isn't used again (the next load makes a new one).
void LeakCleaner::release_dropped_templates(avm::ScriptObject *loader, uint32_t lifetime)
{
    // World3D's lifetimes: 0 use counter, 1 map, 2 global; anything else isn't a reset we know
    if (!active(LIGHTS) || !ours(loader) || !m_lights.setter_mn || lifetime > 2)
        return;
    std::vector<std::pair<Atom, Atom>> cache;
    if (!dictionary_entries(as_object(read_slot(loader, "_loaders")), cache))
        return;
    std::vector<avm::ScriptObject *> materials;   // the cache keeps them alive until reset() runs
    size_t kept = 0;
    for (auto &[url, value] : cache)
    {
        std::vector<std::pair<Atom, Atom>> entry;
        if (!object_entries(as_object(value), entry))
            continue;
        avm::ScriptObject *loader3d = nullptr;
        Atom entry_lifetime = 0;
        for (auto &[name, v] : entry)
        {
            if ((v & 7) == 6)   // an int atom: the lifetime, the entry's only number
                entry_lifetime = v;
            else if (avm::ScriptObject *o = as_object(v); ours(o) && is_class(o, "Loader3D"))
                loader3d = o;
        }
        // reset() drops an entry if entry.lifetime <= lifetime
        if (loader3d && entry_lifetime && (intptr_t(entry_lifetime) >> 3) <= intptr_t(lifetime))
            template_materials(loader3d, materials, kept);
    }
    for (avm::ScriptObject *material : materials)
    {
        if (!installed())
            return;
        flash_stuff::set_property(material, m_lights.setter_mn, NULL_ATOM);
        count(LIGHTS, 1);
    }
    if (kept)
        utils::log("[cleaner: lights] {} light picker material(s) of dropped particle templates still "
                   "used by a copy: kept\n", kept);
}

// The materials with a light picker of a cached template (the Loader3D's first ParticleGroup child,
// as handleLoadComplete() takes it, and its meshes), if only the template's meshes use them: a
// ParticleGroup copy shares its meshes' materials (Mesh.clone()), the owners are the meshes or
// their sub meshes. One a copy still uses is counted in kept.
void LeakCleaner::template_materials(avm::ScriptObject *loader3d, std::vector<avm::ScriptObject *> &out,
                                     size_t &kept)
{
    avm::ScriptObject *group = nullptr;
    for (avm::ScriptObject *child : vector_objects(as_object(read_slot(loader3d, "_children"))))
    {
        if (ours(child) && is_class(child, "ParticleGroup"))
        {
            group = child;
            break;
        }
    }
    if (!group)
        return; // still loading (or failed): no light picker given yet
    std::vector<avm::ScriptObject *> meshes;
    for (avm::ScriptObject *child : vector_objects(as_object(read_slot(group, "_children"))))
    {
        if (ours(child) && is_class(child, "Mesh"))
            meshes.push_back(child);
    }
    auto is_template_mesh = [&](avm::ScriptObject *mesh)
    {
        return mesh && std::find(meshes.begin(), meshes.end(), mesh) != meshes.end();
    };
    for (avm::ScriptObject *mesh : meshes)
    {
        avm::ScriptObject *material = as_object(read_slot(mesh, "_material"));
        if (!ours(material) || !is_object_atom(read_slot(material, "_lightPicker"))
            || std::find(out.begin(), out.end(), material) != out.end())
            continue;
        bool own = true;
        for (avm::ScriptObject *owner : vector_objects(as_object(read_slot(material, "_owners"))))
        {
            if (!ours(owner))
                continue;
            avm::ScriptObject *of = is_class(owner, "Mesh") ? owner : as_object(read_slot(owner, "_parentMesh"));
            if (!is_template_mesh(of))
            {
                own = false;
                break;
            }
        }
        if (own)
            out.push_back(material);
        else
            kept++;
    }
}

// ---- markers: heat seeking rockets ----

// Runs before disposeThis() of a rocket: Mesh.dispose() takes the heat seeking marker off the
// rocket (what disposeThis would do) and unregisters it from the shared geometry and material
void LeakCleaner::dispose_rocket_marker(avm::ScriptObject *rocket)
{
    if (!active(MARKERS) || !ours(rocket))
        return;
    avm::ScriptObject *mesh = as_object(read_slot(rocket, "_heatSeekingMesh"));
    if (!ours(mesh) || !is_class(mesh, "Mesh"))
        return;
    uint32_t dispose = method_of(mesh, "dispose");
    if (!dispose)
        return;
    mesh->call(dispose);
    count(MARKERS, 1);
}

// ---- particles ----

// Repair robot sparks, engine effects and lock markers: each one is cleaned without the others
bool LeakCleaner::resolve_particles()
{
    // private
    const bool robots = hook_classes(PARTICLES, { { "RepairRobotEffect3D", "cleanup" } }, { "_robots", "_sparks" },
                                     [this](avm::ScriptObject *effect, uint32_t, uintptr_t *)
    {
        dispose_robot_sparks(effect);
    }, true);
    const char *why = nullptr;
    const bool engines = hook_engine_effects(&why);
    if (!engines)
        utils::log("[cleaner: particles] not cleaned: engine effects ({})\n", why);
    const bool locks = hook_lock_views(&why);
    if (!locks)
        utils::log("[cleaner: particles] not cleaned: lock markers ({})\n", why);
    const bool shockwaves = hook_endless_emps(&why);
    if (!shockwaves)
        utils::log("[cleaner: particles] not cleaned: endless EMP effects ({})\n", why);
    return robots || engines || locks || shockwaves ? ready(PARTICLES) : disable(PARTICLES, "no particle effect class found");
}

bool LeakCleaner::hook_endless_emps(const char **why)
{
    // EmpEffect3D: found by its statics (several effects share its instance structure)
    if (m_layout.classes("EmpEffect3D").size() != 1)
    {
        *why = "EmpEffect3D not found";
        return false;
    }
    avm::VTable *particle = instance_vtable("Particle3D", why);
    if (!particle)
        return false;
    if (!m_layout.member(particle->traits, "_view", GameLayout::FIELD)
        || !m_layout.member(particle->traits, "_autoDisposeDelayMs", GameLayout::FIELD))
    {
        *why = "Particle3D fields not found";
        return false;
    }
    const auto &group = m_layout.classes("ParticleGroup");
    if (group.size() != 1 || !m_layout.member(group[0], "_eventList", GameLayout::FIELD))
    {
        *why = "ParticleGroup._eventList not found";
        return false;
    }
    // protected; EmpEffect3D.initAndPlay() reaches it through StandaloneParticle3D's super calls
    avm::MethodEnv *env = hookable(particle, "initAndPlay", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *effect, uint32_t, uintptr_t *) { end_endless_emp(effect); });
    return true;
}

// Runs before Particle3D.initAndPlay() (every 3D particle effect; only EMP effects are looked at):
// the particles are loaded (_view set), and the rest of initAndPlay() starts the auto dispose timer
// when a delay is set. A particle file without events has no "end": give the view a delay, after
// which Particle3D.handleAutoDispose() disposes it the game's own way (out of the update and render
// lists, back to the particle pool). One with events (the other EMP types) is left alone: it ends
// at its "end" event.
void LeakCleaner::end_endless_emp(avm::ScriptObject *effect)
{
    // longer than any EMP effect plays (the ones that end by themselves take a few seconds)
    static constexpr int32_t ENDLESS_EMP_MS = 10000;
    if (!active(PARTICLES) || !ours(effect) || !is_class(effect, "EmpEffect3D"))
        return;
    if (read_slot(effect, "_autoDisposeDelayMs") != int_atom(0))
        return;   // a timer of its own (none in this client)
    avm::ScriptObject *view = as_object(read_slot(effect, "_view"));
    if (!view || !ours(view) || !is_class(view, "ParticleGroup"))
        return;
    const Atom events = read_slot(view, "_eventList");
    avm::ScriptObject *list = as_object(events);
    std::vector<Atom> items;
    if (events == 0 || (list && (!vector_atoms(list, items) || !items.empty())))
        return;   // events (or an unexpected list): it ends by itself
    if (write_slot(effect, "_autoDisposeDelayMs", int_atom(ENDLESS_EMP_MS)))
        count(PARTICLES, 1);
}

bool LeakCleaner::hook_engine_effects(const char **why)
{
    avm::VTable *engines = instance_vtable("Engines3D", why);
    if (!engines)
        return false;
    if (!m_layout.member(engines->traits, "_engineViews", GameLayout::FIELD)
        || !m_layout.member(engines->traits, "_speedBuffViews", GameLayout::FIELD))
    {
        *why = "Engines3D fields not found";
        return false;
    }
    const auto &group = m_layout.classes("ParticleGroup");
    const auto &animator = m_layout.classes("ParticleGroupAnimator");
    if (group.size() != 1 || animator.size() != 1
        || !m_layout.member(group[0], "_animator", GameLayout::FIELD)
        || !m_layout.member(group[0], "_particleMeshes", GameLayout::FIELD)
        || !m_layout.member(animator[0], "dispose", GameLayout::METHOD))
    {
        *why = "ParticleGroup members not found";
        return false;
    }
    avm::MethodEnv *env = hookable(engines, "disposeEffects", why);   // private
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *engines, uint32_t, uintptr_t *)
    {
        dispose_engine_effects(engines);
    });
    return true;
}

// Runs before Engines3D.disposeEffects(fade) (ship view disposed, quality or engine slots
// changed), which pops the engine and speed buff clones and only takes them off the ship (the
// engine ones after a fade-out tween that needs their parent). What ParticleGroup.dispose() does
// but taking the group off its parent: its animator, then its meshes (off the shared geometry's
// listeners and the shared materials' owners). Disposing them twice does nothing.
void LeakCleaner::dispose_engine_effects(avm::ScriptObject *engines)
{
    if (!active(PARTICLES) || !ours(engines) || !is_class(engines, "Engines3D"))
        return;
    for (const char *field : { "_engineViews", "_speedBuffViews" })
    {
        for (avm::ScriptObject *group : vector_objects(as_object(read_slot(engines, field))))
        {
            if (!installed())
                return;
            if (!ours(group) || !is_class(group, "ParticleGroup"))
                continue;
            if (avm::ScriptObject *animator = as_object(read_slot(group, "_animator")))
            {
                if (uint32_t dispose = ours(animator) ? method_of(animator, "dispose") : 0)
                    animator->call(dispose);
            }
            for (avm::ScriptObject *mesh : vector_objects(as_object(read_slot(group, "_particleMeshes"))))
            {
                if (!installed())
                    return;
                if (uint32_t dispose = ours(mesh) && is_class(mesh, "Mesh") ? method_of(mesh, "dispose") : 0)
                    mesh->call(dispose);
            }
            count(PARTICLES, 1);
        }
    }
}

// Runs before RepairRobotEffect3D.cleanup() (on reload and disposeView): ParticleGroup.dispose(),
// as the game's ObjectsPool does for clones, takes the sparks off the robot and unregisters their
// meshes from the shared geometries and materials. The robots keep their (disposed) _sparks: a
// pending sparksOff() still sets its visibility. Disposing a group twice does nothing.
void LeakCleaner::dispose_robot_sparks(avm::ScriptObject *effect)
{
    if (!active(PARTICLES) || !ours(effect))
        return;

    std::vector<avm::ScriptObject *> groups;
    for (avm::ScriptObject *robot : vector_objects(as_object(read_slot(effect, "_robots"))))
    {
        if (avm::ScriptObject *sparks = as_object(read_slot(robot, "_sparks")))
            groups.push_back(sparks);
    }
    if (avm::ScriptObject *sparks = as_object(read_slot(effect, "_sparks")))   // the template clone
        groups.push_back(sparks);

    for (avm::ScriptObject *group : groups)
    {
        if (!installed())
            return;
        if (!ours(group) || !is_class(group, "ParticleGroup"))
            continue;
        uint32_t dispose = method_of(group, "dispose");
        if (!dispose)
            continue;
        group->call(dispose);
        count(PARTICLES, 1);
    }
}

// ---- cannons ----

bool LeakCleaner::resolve_cannons()
{
    const char *why = nullptr;
    const auto &shots = m_layout.classes("CannonShotEffect");
    if (shots.size() != 1)
        return disable(CANNONS, "CannonShotEffect not found");
    if (!m_layout.member(shots[0], "_type", GameLayout::FIELD))   // Effect._type
        return disable(CANNONS, "Effect._type not found");
    avm::VTable *manager = instance_vtable("EffectManager", &why);
    if (!manager)
        return disable(CANNONS, why);
    avm::MethodEnv *env = hookable(manager, "playEffect", &why);
    if (!env)
        return disable(CANNONS, why);

    m_cannon_shot = shots[0];
    hook_before(env, [this](avm::ScriptObject *, uint32_t argc, uintptr_t *argv)
    {
        if (argc >= 1)   // playEffect(effect)
            make_cannon_shot_one_shot(avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])));
    });
    return ready(CANNONS);
}

// Runs before EffectManager.playEffect(effect) (every effect: compares a pointer first)
void LeakCleaner::make_cannon_shot_one_shot(avm::ScriptObject *effect)
{
    if (!effect || !m_cannon_shot || !ours(effect) || effect->vtable->traits != m_cannon_shot || !active(CANNONS))
        return;
    if (read_slot(effect, "_type") != int_atom(1))   // Effect.PERSISTANT
        return;
    write_slot(effect, "_type", int_atom(0));         // Effect.NOT_PERSISTANT
    count(CANNONS, 1);
}

// ---- models ----

bool LeakCleaner::resolve_models()
{
    // the UsageGroup's notUsed listeners (private)
    return hook_classes(MODELS, { { "GeometryLoader", "disposeGeometry" }, { "TextureLoader", "disposeTexture" } },
                        { "_loaders", "_pool" },
                        [this](avm::ScriptObject *loader, uint32_t argc, uintptr_t *argv)
    {
        if (argc >= 1)   // disposeGeometry(content) / disposeTexture(content)
            release_use_counter(loader, avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])));
    });
}

// Runs before GeometryLoader.disposeGeometry(content) / TextureLoader.disposeTexture(content), the
// notUsed listener of the loader's UsageGroup. Those dispose the content (and forget its single
// loader) only if its loader lives as long as its use counter (lifetime LIFETIME_USE_COUNTER, 0).
void LeakCleaner::release_use_counter(avm::ScriptObject *loader, avm::ScriptObject *content)
{
    if (!active(MODELS) || !ours(loader) || !ours(content))
        return;

    // the content's single loader (the first one, as disposeX takes): is it disposed now?
    std::vector<avm::ScriptObject *> singles;
    if (!dictionary_values(as_object(read_slot(loader, "_loaders")), singles))
        return;
    bool disposed = false;
    for (avm::ScriptObject *single : singles)
    {
        if (!ours(single) || as_object(read_slot(single, "_content")) != content)
            continue;
        const Atom lifetime = read_slot(single, "lifetime");
        disposed = (lifetime & 7) == 6 && (intptr_t(lifetime) >> 3) <= 0;   // uint, int atom
        break;
    }
    if (!disposed)
        return; // kept (a longer lifetime): its counter is used again

    // its UsageCounter: a value of the group's weak-keyed Dictionary with this target
    avm::ScriptObject *group = as_object(read_slot(loader, "_pool"));
    if (!ours(group) || !is_class(group, "UsageGroup"))
        return;
    std::vector<avm::ScriptObject *> counters;
    if (!dictionary_values(as_object(read_slot(group, "_usage")), counters))
        return;
    for (avm::ScriptObject *counter : counters)
    {
        if (!ours(counter) || !is_class(counter, "UsageCounter")
            || as_object(read_slot(counter, "_target")) != content)
            continue;
        // the counter itself, not null: should the game ever count the disposed content again,
        // notUsed then names no loader's content (null would match a loader still loading)
        write_slot(counter, "_target", reinterpret_cast<Atom>(counter) | 1);
        count(MODELS, 1);
        return;
    }
}

// ---- meshes ----

// Pooled meshes (ObjectsPool) and cached clips (Helper): either one is cleaned without the other
bool LeakCleaner::resolve_meshes()
{
    const char *why = nullptr;
    const bool pools = hook_pooled_meshes(&why);
    if (!pools)
        utils::log("[cleaner: meshes] not cleaned: pooled meshes ({})\n", why);
    const bool clips = hook_cached_clips(&why);
    if (!clips)
        utils::log("[cleaner: meshes] not cleaned: cached clips ({})\n", why);
    return pools || clips ? ready(MESHES) : disable(MESHES, "neither ObjectsPool nor Helper found");
}

bool LeakCleaner::hook_pooled_meshes(const char **why)
{
    avm::ScriptObject *cls = class_object("ObjectsPool", why);
    if (!cls)
        return false;
    if (!slot_name(cls, "_pools"))
    {
        *why = "ObjectsPool._pools not found";
        return false;
    }
    avm::MethodEnv *env = hookable(cls->vtable, "clearPool", why);   // static
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *pool_class, uint32_t, uintptr_t *) { dispose_pooled_meshes(pool_class); });
    return true;
}

// Runs before ObjectsPool.clearPool(): what its disposeObject() does for a mesh (unregister it
// from its geometry and material), for the meshes clearPool() would only drop
void LeakCleaner::dispose_pooled_meshes(avm::ScriptObject *pool_class)
{
    if (!active(MESHES) || !ours(pool_class))
        return;
    std::vector<avm::ScriptObject *> pools;
    if (!dictionary_values(as_object(read_slot(pool_class, "_pools")), pools))
        return;
    std::vector<avm::ScriptObject *> meshes;
    for (avm::ScriptObject *pool : pools)
    {
        for (avm::ScriptObject *item : vector_objects(pool))
        {
            if (ours(item) && is_class(item, "Mesh"))   // exactly Mesh: not IDisposable, not ParticleGroup
                meshes.push_back(item);
        }
    }
    // the pools keep them alive until clearPool() empties them, after us
    for (avm::ScriptObject *mesh : meshes)
    {
        if (!installed())
            return;
        if (uint32_t dispose = method_of(mesh, "dispose"))
        {
            mesh->call(dispose);
            count(MESHES, 1);
        }
    }
}

// ---- meshes: debug axes ----

// The Tridents on away3d's default material (DefaultMaterialManager._defaultMaterial._owners):
// only the debug axes of Map and POIZoneManager, never shown. Resolved on the first pass.
void LeakCleaner::dispose_debug_axes()
{
    auto &f = m_axes;
    if (!active(MESHES) || !m_game.m_main)
        return;
    if (!f.resolved)
    {
        f.resolved = true;
        const char *why = nullptr;
        avm::ScriptObject *manager = class_object("DefaultMaterialManager", &why);
        if (manager && !slot_name(manager, "_defaultMaterial"))
            why = "DefaultMaterialManager._defaultMaterial not found";
        else if (manager && m_layout.classes("Trident").size() != 1)
            why = "Trident not found";
        else if (manager)
            f.manager = manager;
        if (!f.manager)
            utils::log("[cleaner: meshes] not cleaned: debug axes ({})\n", why);
    }
    if (!f.manager || !ours(f.manager))
        return;

    // null until the first mesh without a material
    avm::ScriptObject *material = as_object(read_slot(f.manager, "_defaultMaterial"));
    if (!material || !ours(material))
        return;
    // collect first, dispose after: each dispose() takes its Trident out of the list
    std::vector<avm::ScriptObject *> axes;
    for (avm::ScriptObject *owner : vector_objects(as_object(read_slot(material, "_owners"))))
    {
        if (axes.size() >= 100)
            break;
        if (ours(owner) && is_class(owner, "Trident"))
            axes.push_back(owner);
    }
    for (avm::ScriptObject *trident : axes)
    {
        if (uint32_t dispose = method_of(trident, "dispose"))   // Mesh.dispose()
        {
            trident->call(dispose);
            count(MESHES, 1);
        }
        if (!installed())
            return;
    }
}

// ---- zones ----

bool LeakCleaner::resolve_zones()
{
    return hook_classes(ZONES, { { "TileMapPoizone3D", "dispose" } }, {},
                        [this](avm::ScriptObject *zone, uint32_t, uintptr_t *) { dispose_zone_tiles(zone); });
}

// Runs before TileMapPoizone3D.dispose(): its children are containers of tile meshes (clones on
// the zone geometries) whose materials the zone made itself (EntityBasicMaterial, one per texture).
// Mesh.dispose() takes a tile off and unregisters it, then each material's own dispose() leaves
// the light picker and Settings3D (textures stay: the texture loader owns them).
void LeakCleaner::dispose_zone_tiles(avm::ScriptObject *zone)
{
    if (!active(ZONES) || !ours(zone))
        return;
    std::vector<avm::ScriptObject *> meshes, materials;
    for (avm::ScriptObject *container : vector_objects(as_object(read_slot(zone, "_children"))))
    {
        if (!ours(container))
            continue;
        for (avm::ScriptObject *tile : vector_objects(as_object(read_slot(container, "_children"))))
        {
            if (!ours(tile) || !is_class(tile, "Mesh"))
                continue;
            meshes.push_back(tile);
            avm::ScriptObject *material = as_object(read_slot(tile, "_material"));
            if (ours(material) && is_class(material, "EntityBasicMaterial")
                && std::find(materials.begin(), materials.end(), material) == materials.end())
                materials.push_back(material);
        }
    }
    // the zone's display list keeps the tiles (and they their materials) alive until we're done:
    // collect first, then the meshes (Mesh.dispose takes them off), then the materials
    for (avm::ScriptObject *mesh : meshes)
    {
        if (!installed())
            return;
        if (uint32_t dispose = method_of(mesh, "dispose"))
            mesh->call(dispose);
    }
    for (avm::ScriptObject *material : materials)
    {
        if (!installed())
            return;
        if (uint32_t dispose = method_of(material, "dispose"))
            material->call(dispose);
    }
    count(ZONES, meshes.size() + materials.size());
}

// ---- renders ----

bool LeakCleaner::resolve_renders()
{
    const char *why = nullptr;
    avm::VTable *ivtable = instance_vtable("EntityCollector", &why);
    if (!ivtable)
        return disable(RENDERS, why);
    if (!m_layout.member(ivtable->traits, "_entityListItemPool", GameLayout::FIELD)
        || !m_layout.member(ivtable->traits, "_renderableListItemPool", GameLayout::FIELD))
        return disable(RENDERS, "EntityCollector fields not found");
    avm::MethodEnv *env = hookable(ivtable, "clear", &why);
    if (!env)
        return disable(RENDERS, why);
    hook_before(env, [this](avm::ScriptObject *collector, uint32_t, uintptr_t *) { clear_stale_entries(collector); });
    return ready(RENDERS);
}

// Runs before EntityCollector.clear() (each frame, each collector)
void LeakCleaner::clear_stale_entries(avm::ScriptObject *collector)
{
    if (!active(RENDERS) || !ours(collector))
        return;
    const uint64_t now = flash_ipc::now_ms();
    if (m_render_passes.size() > 64)   // collectors live as long as their view: a few
        m_render_passes.clear();
    uint64_t &last = m_render_passes[collector];
    if (now - last < 15000)
        return;
    last = now;
    // EntityListItem.entity, RenderableListItem.renderable
    count(RENDERS, clear_pool_entries(as_object(read_slot(collector, "_entityListItemPool")), 0)
                       + clear_pool_entries(as_object(read_slot(collector, "_renderableListItemPool")), 1));
}

// The pool's entries past the last frame's (_index, until clear() resets it): their old object.
// The entry classes (two plain fields) are too common to find by structure, so the field is
// taken by its position in the entries' own class (a wrong one is harmless: an unused entry's
// fields are all set again when the pool hands it out).
uint64_t LeakCleaner::clear_pool_entries(avm::ScriptObject *pool, uint16_t position)
{
    if (!ours(pool))
        return 0;
    const Atom index = read_slot(pool, "_index");
    if ((index & 7) != 6)   // an int
        return 0;
    const size_t used = intptr_t(index) > 0 ? size_t(intptr_t(index) >> 3) : 0;
    const auto entries = vector_objects(as_object(read_slot(pool, "_pool")));   // never has holes
    if (used >= entries.size() || !ours(entries[used]))
        return 0;
    avm::Traits *traits = entries[used]->vtable->traits;
    avm::Multiname *field = own_field(entries[used], position);
    if (!field)
        return 0;
    uint64_t cleared = 0;
    for (size_t i = used; i < entries.size(); i++)
    {
        if (!ours(entries[i]) || entries[i]->vtable->traits != traits)
            continue;
        if (is_object_atom(flash_stuff::get_property(entries[i], field)))
        {
            flash_stuff::set_property(entries[i], field, NULL_ATOM);
            cleared++;
        }
    }
    return cleared;
}

// ---- countdowns ----

bool LeakCleaner::resolve_countdowns()
{
    const char *why = nullptr;
    avm::VTable *recipe = instance_vtable("AssemblyRecipeModel", &why);
    if (!recipe)
        return disable(COUNTDOWNS, why);
    if (!m_layout.member(recipe->traits, "_type", GameLayout::FIELD) || !m_layout.member(recipe->traits, "_state", GameLayout::FIELD))
        return disable(COUNTDOWNS, "AssemblyRecipeModel fields not found");
    avm::MethodEnv *set_type = hookable(recipe, "type", &why, GameLayout::SETTER);
    if (!set_type)
        return disable(COUNTDOWNS, why);
    avm::VTable *model = instance_vtable("AssemblyModel", &why);
    avm::MethodEnv *remove = model ? hookable(model, "internalRemove", &why) : nullptr;   // private
    if (!remove)
        return disable(COUNTDOWNS, why);
    avm::VTable *timer_state = instance_vtable("AssemblyTimerState", &why);
    avm::MethodEnv *dispose = timer_state ? hookable(timer_state, "dispose", &why) : nullptr;
    if (!dispose)
        return disable(COUNTDOWNS, why);

    // recipe.type = next: the old type's countdown
    hook_before(set_type, [this](avm::ScriptObject *recipe, uint32_t argc, uintptr_t *argv)
    {
        if (!active(COUNTDOWNS) || !ours(recipe) || argc < 1)
            return;
        // arguments come as the method takes them: an object is a pointer, not an atom
        avm::ScriptObject *old = as_object(read_slot(recipe, "_type"));
        if (old && old != avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])))
            stop_countdown(old, "time");
    });
    // internalRemove(recipe): the recipe leaves the model, its type's and state's countdowns
    hook_before(remove, [this](avm::ScriptObject *, uint32_t argc, uintptr_t *argv)
    {
        avm::ScriptObject *recipe = argc >= 1 ? avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])) : nullptr;
        if (!active(COUNTDOWNS) || !ours(recipe))
            return;
        stop_countdown(as_object(read_slot(recipe, "_type")), "time");
        stop_countdown(as_object(read_slot(recipe, "_state")), "timer");
    });
    hook_before(dispose, [this](avm::ScriptObject *state, uint32_t, uintptr_t *) { stop_countdown(state, "timer"); });

    // boosters: optional, the recipes are cleaned without them
    avm::VTable *category = instance_vtable("BoosterCategory", &why);
    avm::MethodEnv *cleanup = category && m_layout.member(category->traits, "_activeBooster", GameLayout::FIELD)
        ? hookable(category, "cleanup", &why) : nullptr;
    if (!cleanup)
        utils::log("[cleaner: countdowns] not cleaned: boosters ({})\n", category ? why : "BoosterCategory not found");
    else
    {
        // BoosterCategory.cleanup() empties the category's active boosters: their countdowns
        hook_before(cleanup, [this](avm::ScriptObject *category, uint32_t, uintptr_t *)
        {
            if (!active(COUNTDOWNS) || !ours(category))
                return;
            for (avm::ScriptObject *item : vector_objects(as_object(read_slot(category, "_activeBooster"))))
            {
                if (ours(item) && is_class(item, "PlayerBoosterItem"))
                    stop_countdown(item, "countdown");
            }
        });
    }
    // replaced intervals: optional too
    if (!hook_replaced_intervals(&why))
        utils::log("[cleaner: countdowns] not cleaned: replaced intervals ({})\n", why);
    // removed timer icons: optional too
    if (!hook_removed_timer_icons(&why))
        utils::log("[cleaner: countdowns] not cleaned: timer icons ({})\n", why);
    return ready(COUNTDOWNS);
}

// owner.<field>.stop() (a BindableCountDown): clears its interval. Owners without the field
// (other recipe types and states) have none to stop.
void LeakCleaner::stop_countdown(avm::ScriptObject *owner, const char *field)
{
    if (!active(COUNTDOWNS) || !ours(owner))
        return;
    avm::ScriptObject *countdown = as_object(read_slot(owner, field));
    if (!ours(countdown) || !is_class(countdown, "BindableCountDown"))
        return;
    // only a running one (an item in several lists comes more than once)
    const Atom interval = read_slot(countdown, "_intervalId");
    if ((interval & 7) == 6 && (intptr_t(interval) >> 3) == 0)
        return;
    if (uint32_t stop = method_of(countdown, "stop"))
    {
        countdown->call(stop);
        count(COUNTDOWNS, 1);
    }
}

// Value of a Number atom (an int or a double atom); false for anything else
static bool number_value(Atom a, double &out)
{
    if ((a & 7) == 6)   // kIntptrType
    {
        out = double(intptr_t(a) >> 3);
        return true;
    }
    if ((a & 7) == 7 && (a & ~Atom(7)) != 0)   // kDoubleType: pointer to the double
    {
        out = memory::read<double>(a & ~Atom(7));
        return true;
    }
    return false;
}

bool LeakCleaner::hook_replaced_intervals(const char **why)
{
    avm::VTable *ivtable = instance_vtable("BindableSmartCountDown", why);
    if (!ivtable)
        return false;
    for (const char *field : { "_intervalId", "_stepsInMilisecs", "_factorToMilis", "_value" })
    {
        if (!m_layout.member(ivtable->traits, field, GameLayout::FIELD))
        {
            *why = "BindableSmartCountDown fields not found";
            return false;
        }
    }
    if (!m_layout.member(ivtable->traits, "stop", GameLayout::METHOD))
    {
        *why = "BindableSmartCountDown.stop not found";
        return false;
    }
    // private
    avm::MethodEnv *env = hookable(ivtable, "updateStepSize", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *countdown, uint32_t, uintptr_t *)
    {
        stop_replaced_interval(countdown);
    });
    return true;
}

// Runs before BindableSmartCountDown.updateStepSize(), on every value change (each tick). The step
// period is a day while more than a year is left, an hour while more than a day is left, else a
// second. Only a running countdown whose period is about to change is stopped (clearInterval, id 0);
// updateStepSize() and handleValueChanged() then start the new interval as before.
void LeakCleaner::stop_replaced_interval(avm::ScriptObject *countdown)
{
    if (!active(COUNTDOWNS) || !ours(countdown) || !is_class(countdown, "BindableSmartCountDown"))
        return;
    double interval = 0, value = 0, factor = 0, period = 0;
    if (!number_value(read_slot(countdown, "_intervalId"), interval) || interval == 0)
        return;
    if (!number_value(read_slot(countdown, "_value"), value)
        || !number_value(read_slot(countdown, "_factorToMilis"), factor)
        || !number_value(read_slot(countdown, "_stepsInMilisecs"), period))
        return;
    constexpr double SEC = 1000, HOUR = SEC * 3600, DAY = HOUR * 24, YEAR = DAY * 365;
    const double left = value * factor;   // NaN compares false, as in the game
    const double next = left > YEAR ? DAY : left > DAY ? HOUR : SEC;
    if (next == period)
        return;
    if (uint32_t stop = method_of(countdown, "stop"))
    {
        countdown->call(stop);
        count(COUNTDOWNS, 1);
    }
}

// A TimerIconTrait (the timer over a battle station, a crate or plague timer) counts down with its
// own BindableCountDown. The effects take the trait off the entity (MapEntity.removeTrait) but never
// stop the countdown: its interval keeps the trait alive, and through the changed signal its last
// TimerIconView, the icon row, the HUD and the entity, until the count reaches 0 (hours for a
// station's deflector). On the BL maps every revive of the ship left a dead station behind.
// A removed trait isn't added again (the effects make a new one), so its countdown can stop.
bool LeakCleaner::hook_removed_timer_icons(const char **why)
{
    avm::VTable *trait = instance_vtable("TimerIconTrait", why);
    if (!trait)
        return false;
    if (!m_layout.member(trait->traits, "seconds", GameLayout::FIELD))
    {
        *why = "TimerIconTrait.seconds not found";
        return false;
    }
    avm::VTable *entity = instance_vtable("MapEntity", why);
    avm::MethodEnv *env = entity ? hookable(entity, "removeTrait", why) : nullptr;
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *, uint32_t argc, uintptr_t *argv)
    {
        // arguments come as the method takes them: an object is a pointer, not an atom
        avm::ScriptObject *removed = argc >= 1 ? avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])) : nullptr;
        if (active(COUNTDOWNS) && ours(removed) && is_class(removed, "TimerIconTrait"))
            stop_countdown(removed, "seconds");
    });
    return true;
}

// ---- meshes: cached clips ----

bool LeakCleaner::hook_cached_clips(const char **why)
{
    avm::ScriptObject *cls = class_object("Helper", why);
    if (!cls)
        return false;
    if (!slot_name(cls, "_cache"))
    {
        *why = "Helper._cache not found";
        return false;
    }
    avm::MethodEnv *env = hookable(cls->vtable, "clearCache", why);   // static
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *helper_class, uint32_t, uintptr_t *) { dispose_cached_clips(helper_class); });
    return true;
}

// Runs before Helper.clearCache(): Mesh.dispose() takes each cached prototype off its static
// geometry and material (what nothing in the game does for them)
void LeakCleaner::dispose_cached_clips(avm::ScriptObject *helper_class)
{
    if (!active(MESHES) || !ours(helper_class))
        return;
    std::vector<avm::ScriptObject *> cached;
    if (!dictionary_values(as_object(read_slot(helper_class, "_cache")), cached))
        return;
    // the cache keeps them alive until clearCache() empties it, after us
    for (avm::ScriptObject *mesh : cached)
    {
        if (!installed())
            return;
        if (!ours(mesh) || !is_class(mesh, "Mesh"))
            continue;
        if (uint32_t dispose = method_of(mesh, "dispose"))
        {
            mesh->call(dispose);
            count(MESHES, 1);
        }
    }
}

// ---- logs ----

// The gate builder's log, the log window's mediators and the Kronos text: each one is cleaned without the others
bool LeakCleaner::resolve_logs()
{
    const char *why = nullptr;
    const bool builder = hook_builder_log(&why);
    if (!builder)
        utils::log("[cleaner: logs] not cleaned: gate builder log ({})\n", why);
    const bool mediators = hook_log_mediators(&why);
    if (!mediators)
        utils::log("[cleaner: logs] not cleaned: log window mediators ({})\n", why);
    const bool kronos = hook_kronos_text(&why);
    if (!kronos)
        utils::log("[cleaner: logs] not cleaned: Kronos text ({})\n", why);
    return builder || mediators || kronos ? ready(LOGS)
                                          : disable(LOGS, "none of LogView, LogWindowMediator, KronosGateProgressionView found");
}

bool LeakCleaner::hook_kronos_text(const char **why)
{
    avm::VTable *ivtable = instance_vtable("KronosGateProgressionView", why);
    if (!ivtable)
        return false;
    avm::VTable *model = instance_vtable("GalaxyGateBuilderModel", why);
    if (!model)
        return false;
    if (!m_layout.member(ivtable->traits, "model", GameLayout::FIELD)
        || !m_layout.member(model->traits, "displayedGateID", GameLayout::FIELD))
    {
        *why = "fields not found";
        return false;
    }
    avm::MethodEnv *env = hookable(ivtable, "updateTextFieldsContent", why);   // private
    if (!env)
        return false;
    return hook_skip_if(env, [this](avm::ScriptObject *view, uint32_t, uintptr_t *) { return kronos_view_hidden(view); },
                        why);
}

// Runs before KronosGateProgressionView.updateTextFieldsContent(): true (the call is skipped) while the
// gate builder shows another gate. Kronos is gate 12: GalaxyGateBuilderModel.setGate(12) sets
// displayedGateID, then the Kronos mode, whose event makes the view fill its fields and fade in.
bool LeakCleaner::kronos_view_hidden(avm::ScriptObject *view)
{
    static constexpr int32_t KRONOS_GATE = 12;
    if (!active(LOGS) || !ours(view))
        return false;
    avm::ScriptObject *model = as_object(read_slot(view, "model"));
    if (!model || !ours(model) || !is_class(model, "GalaxyGateBuilderModel"))
        return false;
    const Atom gate = read_slot(model, "displayedGateID");
    if ((gate & 7) != 6 || gate == int_atom(KRONOS_GATE))   // an int atom (kIntptrType)
        return false;
    count(LOGS, 1);
    return true;
}

bool LeakCleaner::hook_builder_log(const char **why)
{
    avm::VTable *ivtable = instance_vtable("LogView", why);
    if (!ivtable)
        return false;
    for (const char *field : { "historyList", "historyBars", "historyInfos" })
    {
        if (!m_layout.member(ivtable->traits, field, GameLayout::FIELD))
        {
            *why = "LogView fields not found";
            return false;
        }
    }
    // the game's MovieClipUtils.removeDisplayObject(clip): removeChild from its parent, if any
    avm::ScriptObject *utils_class = class_object("MovieClipUtils", why);
    if (!utils_class)
        return false;
    m_builder.remove_index = method_of(utils_class, "removeDisplayObject");   // static
    if (!m_builder.remove_index)
    {
        *why = "MovieClipUtils.removeDisplayObject not found";
        return false;
    }
    m_builder.clip_utils = utils_class;
    avm::MethodEnv *env = hookable(ivtable, "unshiftOutput", why);   // private
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *log, uint32_t, uintptr_t *) { trim_builder_log(log); });
    return true;
}

// The dense atoms of an Array (its storage a block of our GC), false if it isn't one
bool LeakCleaner::array_atoms(avm::ScriptObject *array, std::vector<Atom> &out)
{
    if (!ours(array) || !is_class(array, "Array"))
        return false;
    auto *list = reinterpret_cast<avm::Array *>(array);
    if (!list->data || avm::get_block_header(list->data)->gc != m_game.m_gc)
        return false;
    // dense storage: ListData { vtable, uint32 len, ..., Atom entries[] }
    const uint32_t dense_len = *reinterpret_cast<uint32_t *>(reinterpret_cast<uintptr_t>(list->data) + 8);
    const uint32_t n = std::min(list->size, dense_len);
    out.assign(&(*list)[0], &(*list)[0] + n);
    return true;
}

// Runs before LogView.unshiftOutput() (each new line of the builder's log)
void LeakCleaner::trim_builder_log(avm::ScriptObject *log)
{
    // as many lines as the game's own log window keeps (LogWindowMediator.MAX_MESSAGES), trimmed
    // in batches
    static constexpr size_t KEEP = 25, TRIM_AT = 50;
    auto &f = m_builder;
    if (!active(LOGS) || !ours(log))
        return;
    avm::ScriptObject *list = as_object(read_slot(log, "historyList"));
    avm::ScriptObject *bars_array = as_object(read_slot(log, "historyBars"));
    avm::ScriptObject *infos_array = as_object(read_slot(log, "historyInfos"));
    std::vector<Atom> bars, infos;
    if (!ours(list) || !array_atoms(bars_array, bars) || !array_atoms(infos_array, infos)
        || bars.size() != infos.size() || bars.size() <= TRIM_AT)
        return;
    if (!ours(f.clip_utils))
        return;
    // the oldest lines first in both arrays (pushed): their clips leave the list, through the
    // game's own helper (it checks the parent first)
    const size_t drop = bars.size() - KEEP;
    for (size_t i = 0; i < drop; i++)
    {
        avm::ScriptObject *bar = as_object(bars[i]);
        // the method's own code takes a typed object argument as a pointer, not an atom
        if (bar && ours(bar))
            f.clip_utils->call(f.remove_index, bar);
        if (!installed())
            return;
    }
    // both arrays keep the same newest entries (the game reads them in step)
    avm::MethodEnv *env = f.clip_utils->vtable->methods[f.remove_index];
    auto *new_bars = reinterpret_cast<avm::ScriptObject *>(flash_stuff::newarray(env, uint32_t(KEEP), bars.data() + drop));
    auto *new_infos = reinterpret_cast<avm::ScriptObject *>(flash_stuff::newarray(env, uint32_t(KEEP), infos.data() + drop));
    if (!ours(new_bars) || !ours(new_infos))
        return;
    write_slot(log, "historyBars", reinterpret_cast<Atom>(new_bars) | 1);
    write_slot(log, "historyInfos", reinterpret_cast<Atom>(new_infos) | 1);
    // the labels cache (_cleanedOutput: hash -> cleaned text) only grows too: a new empty one,
    // the game fills it again for the lines it shows
    auto *new_cache = reinterpret_cast<avm::ScriptObject *>(flash_stuff::newarray(env, 0, nullptr));
    if (ours(new_cache))
        write_slot(log, "_cleanedOutput", reinterpret_cast<Atom>(new_cache) | 1);
    count(LOGS, drop);
}

// ---- lists ----

bool LeakCleaner::resolve_lists()
{
    auto &f = m_lists;
    f.resolved = true;
    const char *why = nullptr;
    avm::ScriptObject *cls = class_object("UIInstanceRepository", &why);
    if (!cls)
        return disable(LISTS, why);
    avm::VTable *ivtable = cls->vtable->ivtable;
    if (!ivtable || !slot_name(cls, "repositoryInstances") || !m_layout.member(ivtable->traits, "_instances", GameLayout::FIELD))
        return disable(LISTS, "UIInstanceRepository members not found");
    // DisplayObject.stage and .name, read only on the repository's components
    f.stage_mn = m_game.m_const_pool->find_public("", "stage");
    f.name_mn = m_game.m_const_pool->find_public("", "name");
    if (!f.stage_mn || !f.name_mn)
        return disable(LISTS, "public 'stage' or 'name' not found");
    f.repository_class = cls;
    return ready(LISTS);
}

static inline bool is_string_atom(Atom a) { return (a & 7) == 2 && (a & ~Atom(7)) != 0; }

// obj's class is Flash's DisplayObject or derives from it (stage and name are its getters: read
// them on anything else and the VM throws)
bool LeakCleaner::is_display_object(avm::ScriptObject *obj)
{
    static const char DISPLAY_OBJECT[] = "DisplayObject?";   // m_class_checks key
    check_caches();
    const LookupKey key { obj->vtable->traits, DISPLAY_OBJECT };
    auto it = m_class_checks.find(key);
    if (it == m_class_checks.end())
    {
        bool is = false;
        avm::Traits *t = obj->vtable->traits;
        for (int depth = 0; t && depth < 32 && !is; t = t->base, depth++)
            is = t->name() == "DisplayObject" && t->ns && t->ns->get_uri() == "flash.display";
        it = m_class_checks.emplace(key, is).first;
    }
    return it->second;
}

void LeakCleaner::prune_list_items()
{
    auto &f = m_lists;
    if (!active(LISTS) || !m_game.m_main)
        return;
    if (!f.resolved && !resolve_lists())
        return;
    if (!f.repository_class)
        return;
    // UIInstanceRepository.repositoryInstances: module name -> repository
    std::vector<avm::ScriptObject *> repositories;
    if (!dictionary_values(as_object(read_slot(f.repository_class, "repositoryInstances")), repositories))
        return;
    uint64_t cleared = 0;
    for (avm::ScriptObject *repository : repositories)
    {
        if (!ours(repository) || !is_class(repository, "UIInstanceRepository"))
            continue;
        avm::ScriptObject *instances = as_object(read_slot(repository, "_instances"));
        std::vector<std::pair<Atom, Atom>> entries;
        if (!dictionary_entries(instances, entries))
            continue;
        // collect first: the writes change the dictionary we read
        std::vector<avm::String *> stale;
        for (auto &[key, value] : entries)
        {
            avm::ScriptObject *component = as_object(value);
            if (!is_string_atom(key) || !component || !ours(component) || !is_display_object(component))
                continue;
            if (flash_stuff::get_property(component, f.stage_mn) != NULL_ATOM)
                continue;   // on the stage
            const Atom name = flash_stuff::get_property(component, f.name_mn);
            auto *key_string = reinterpret_cast<avm::String *>(key & ~Atom(7));
            if (is_string_atom(name)
                && reinterpret_cast<avm::String *>(name & ~Atom(7))->read() == key_string->read())
                continue;   // still registered under its own name
            stale.push_back(key_string);
        }
        for (avm::String *key : stale)
        {
            if (!installed())
                return;
            // repository[key] = null, through the VM: the public QName of that key
            avm::Multiname mn = *f.stage_mn;
            mn.name = key;
            flash_stuff::set_property(instances, &mn, NULL_ATOM);
            cleared++;
        }
    }
    count(LISTS, cleared);
}

// ---- news ----

bool LeakCleaner::resolve_news()
{
    const char *why = nullptr;
    avm::VTable *ivtable = instance_vtable("CommandCenterNewsRepository", &why);
    if (!ivtable)
        return disable(NEWS, why);
    if (!m_layout.member(ivtable->traits, "_eventBasedNewsByType", GameLayout::FIELD))
        return disable(NEWS, "CommandCenterNewsRepository._eventBasedNewsByType not found");
    avm::MethodEnv *env = hookable(ivtable, "parseNews", &why);   // private
    if (!env)
        return disable(NEWS, why);
    // before parseNews(): a new empty map (an Array: a dynamic object like the {} it replaces)
    hook_before(env, [this, env](avm::ScriptObject *repository, uint32_t, uintptr_t *)
    {
        if (!active(NEWS) || !ours(repository))
            return;
        auto *map = reinterpret_cast<avm::ScriptObject *>(flash_stuff::newarray(env, 0, nullptr));
        if (ours(map) && write_slot(repository, "_eventBasedNewsByType", reinterpret_cast<Atom>(map) | 1))
            count(NEWS, 1);
    });
    return ready(NEWS);
}

// ---- features ----

// The features menu's listeners, the battle pass quests, its reward pictures and their slide shows:
// each one is cleaned without the others
bool LeakCleaner::resolve_features()
{
    const char *why = nullptr;
    const bool listeners = hook_feature_listeners(&why);
    if (!listeners)
        utils::log("[cleaner: features] not cleaned: space search listeners ({})\n", why);
    const bool quests = hook_battle_pass_quests(&why);
    if (!quests)
        utils::log("[cleaner: features] not cleaned: battle pass quests ({})\n", why);
    const bool pictures = hook_reward_pictures(&why);
    if (!pictures)
        utils::log("[cleaner: features] not cleaned: battle pass reward pictures ({})\n", why);
    return listeners || quests || pictures
               ? ready(FEATURES)
               : disable(FEATURES, "none of FeatureInitCommand, BattlePassUIData, BattlePassExchangeDataAssigner found");
}

bool LeakCleaner::hook_feature_listeners(const char **why)
{
    avm::VTable *command = instance_vtable("FeatureInitCommand", why);
    if (!command)
        return false;
    for (const char *field : { "spaceSearchMissionsData", "spaceSearchRewardsData", "spaceSearchUIData" })
    {
        if (!m_layout.member(command->traits, field, GameLayout::FIELD))
        {
            *why = "FeatureInitCommand fields not found";
            return false;
        }
    }
    for (const char *data : { "TabSpaceSearchMissionsData", "TabSpaceSearchRewardsData", "SpaceSearchUIData" })
    {
        const auto &classes = m_layout.classes(data);
        if (classes.size() != 1 || !m_layout.member(classes[0], "changed", GameLayout::FIELD))
        {
            *why = "space search data classes not found";
            return false;
        }
    }
    avm::MethodEnv *env = hookable(command, "onSpaceSearchChanged", why);   // private
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *command, uint32_t, uintptr_t *)
    {
        drop_duplicate_feature_listeners(command);
    });
    return true;
}

bool LeakCleaner::hook_battle_pass_quests(const char **why)
{
    avm::VTable *data = instance_vtable("BattlePassUIData", why);
    if (!data)
        return false;
    if (!m_layout.member(data->traits, "_objectives", GameLayout::FIELD))
    {
        *why = "BattlePassUIData._objectives not found";
        return false;
    }
    // Vector.length, set only on a Vector
    if (!(m_features.length_mn = m_game.m_const_pool->find_public("", "length")))
    {
        *why = "public 'length' not found";
        return false;
    }
    avm::MethodEnv *env = hookable(data, "updateInfo", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *data, uint32_t, uintptr_t *) { clear_battle_pass_quests(data); });
    return true;
}

// Runs before BattlePassUIData.updateInfo(): it parses every quest of the battle pass again and
// adds them to _objectives. The old ones have no row any more: the proxy made new ones before.
void LeakCleaner::clear_battle_pass_quests(avm::ScriptObject *data)
{
    if (!active(FEATURES) || !ours(data))
        return;
    avm::ScriptObject *quests = as_object(read_slot(data, "_objectives"));
    std::vector<Atom> old;
    if (!quests || !ours(quests) || !vector_atoms(quests, old) || old.empty())
        return;
    flash_stuff::set_property(quests, m_features.length_mn, int_atom(0));
    count(FEATURES, old.size());
}

bool LeakCleaner::hook_reward_pictures(const char **why)
{
    auto &f = m_features;
    avm::VTable *row = instance_vtable("BattlePassExchangeDataAssigner", why);
    if (!row)
        return false;
    avm::VTable *show = instance_vtable("ImageSlideShow", why);
    if (!show)
        return false;
    if (!m_layout.member(row->traits, "_rewardImg", GameLayout::FIELD) || m_layout.classes("ItemLoader").empty()
        || m_layout.classes("ItemPackageLoader").empty())
    {
        *why = "BattlePassExchangeDataAssigner._rewardImg, ItemLoader or ItemPackageLoader not found";
        return false;
    }
    // the game's MovieClipUtils.removeDisplayObject(clip): removeChild from its parent, if any
    f.clip_utils = class_object("MovieClipUtils", why);
    if (!f.clip_utils)
        return false;
    // DisplayObject.parent and DisplayObjectContainer.numChildren, read only on those
    f.parent_mn = m_game.m_const_pool->find_public("", "parent");
    f.children_mn = m_game.m_const_pool->find_public("", "numChildren");
    if (!(f.remove_clip_index = method_of(f.clip_utils, "removeDisplayObject")) || !f.parent_mn || !f.children_mn)
    {
        *why = "MovieClipUtils.removeDisplayObject, public 'parent' or 'numChildren' not found";
        return false;
    }
    avm::MethodEnv *single = hookable(row, "loadSingleRewardImage", why);   // private
    avm::MethodEnv *several = single ? hookable(row, "loadMultipleRewardImage", why) : nullptr;   // private
    avm::MethodEnv *next = several ? hookable(show, "handlePlaybackTimeCompleteEvent", why) : nullptr;   // protected
    // a picture that left its row goes on with its slide show for good: this stops it
    if (!next || !hook_skip_if(next, [this](avm::ScriptObject *show, uint32_t, uintptr_t *)
                               { return slide_show_dropped(show); }, why))
        return false;
    for (avm::MethodEnv *env : { single, several })
        hook_before(env, [this](avm::ScriptObject *row, uint32_t, uintptr_t *) { remove_old_pictures(row); });
    return true;
}

// Runs before BattlePassExchangeDataAssigner.loadSingleRewardImage() and loadMultipleRewardImage()
// (a row of the key exchange list gets its data): they add the new reward picture on top of the old
// one. Their tooltips go with the other tooltips of objects off the stage.
void LeakCleaner::remove_old_pictures(avm::ScriptObject *row)
{
    auto &f = m_features;
    if (!active(FEATURES) || !ours(row) || !ours(f.clip_utils))
        return;
    avm::ScriptObject *image = as_object(read_slot(row, "_rewardImg"));
    if (!image || !ours(image) || !is_display_object(image))
        return;
    const Atom children = flash_stuff::get_property(image, f.children_mn);   // a Coreponent is a Sprite
    const uint32_t get_child = method_of(image, "getChildAt");
    if ((children & 7) != 6 || !get_child)
        return;
    // collect first: removing one moves the others
    std::vector<avm::ScriptObject *> old;
    for (int32_t i = 0, n = int32_t(intptr_t(children) >> 3); i < n; i++)
    {
        auto *child = avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(image->call(get_child, uintptr_t(i))));
        if (child && ours(child) && (is_class(child, "ItemLoader") || is_class(child, "ItemPackageLoader")))
            old.push_back(child);
    }
    for (avm::ScriptObject *picture : old)
    {
        f.clip_utils->call(f.remove_clip_index, picture);   // a typed parameter: the object itself
        if (!installed())
            return;
    }
    count(FEATURES, old.size());
}

// Runs before ImageSlideShow.handlePlaybackTimeCompleteEvent(), which shows the next picture: true
// (the call is skipped, the show ends) for the show of an ItemPackageLoader that is in no row any
// more. The battle pass drops them without stopping them. The first event comes a second after the
// start: a new one is in its row by then.
bool LeakCleaner::slide_show_dropped(avm::ScriptObject *show)
{
    auto &f = m_features;
    if (!active(FEATURES) || !ours(show) || !is_display_object(show))
        return false;
    avm::ScriptObject *loader = as_object(flash_stuff::get_property(show, f.parent_mn));
    if (!loader || !ours(loader) || !is_class(loader, "ItemPackageLoader")
        || flash_stuff::get_property(loader, f.parent_mn) != NULL_ATOM)
        return false;
    count(FEATURES, 1);
    return true;
}

// Runs before FeatureInitCommand.onSpaceSearchChanged(): a changed signal of the space search data
// runs every command listening
void LeakCleaner::drop_duplicate_feature_listeners(avm::ScriptObject *command)
{
    auto &f = m_features;
    if (!active(FEATURES) || !ours(command) || !is_class(command, "FeatureInitCommand"))
        return;
    if (!f.handler_index && !(f.handler_index = method_of(command, "onSpaceSearchChanged")))
    {
        disable(FEATURES, "FeatureInitCommand.onSpaceSearchChanged not found");
        return;
    }
    avm::MethodEnv *handler = command->vtable->methods[f.handler_index];
    for (const char *field : { "spaceSearchMissionsData", "spaceSearchRewardsData", "spaceSearchUIData" })
    {
        avm::ScriptObject *data = as_object(read_slot(command, field));
        if (!data || !ours(data))
            continue;
        // collect first, remove after: Slot.remove() replaces the list
        std::vector<avm::ScriptObject *> others;
        bool listening = false;
        for (avm::ScriptObject *slot : signal_slots(as_object(read_slot(data, "changed"))))
        {
            avm::MethodEnv *env = nullptr;
            avm::ScriptObject *receiver = slot_receiver(slot, &env);
            if (!receiver || env != handler || !is_class(receiver, "FeatureInitCommand"))
                continue;   // another listener (the space search window, ...)
            if (receiver == command)
                listening = true;
            else
                others.push_back(slot);
        }
        // a dispatch runs the list it started with: a command already removed from this signal
        // still runs, and must not remove the one that is left
        if (!listening || others.empty())
            continue;
        if (!f.remove_index && !(f.remove_index = method_of(others.front(), "remove")))
        {
            disable(FEATURES, "Slot.remove not found");
            return;
        }
        for (avm::ScriptObject *slot : others)
        {
            slot->call(f.remove_index);   // Slot.remove(): changed.remove(listener)
            if (!installed())
                return;
        }
        count(FEATURES, others.size());
    }
}

// ---- logs: log window mediators ----

bool LeakCleaner::hook_log_mediators(const char **why)
{
    avm::VTable *view = instance_vtable("View", why);
    if (!view)
        return false;
    avm::VTable *log = instance_vtable("LogWindowMediator", why);
    if (!log)
        return false;
    if (!m_layout.member(view->traits, "mediatorMap", GameLayout::FIELD)
        || !m_layout.member(log->traits, "mediatorName", GameLayout::FIELD)
        || !m_layout.member(log->traits, "onRemove", GameLayout::METHOD))
    {
        *why = "View or LogWindowMediator members not found";
        return false;
    }
    // the map's keys are public names: any public QName, given the mediator's name
    m_public_mn = m_game.m_const_pool->find_public("", "name");
    if (!m_public_mn)
    {
        *why = "public 'name' not found";
        return false;
    }
    avm::MethodEnv *env = hookable(view, "registerMediator", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *view, uint32_t argc, uintptr_t *argv)
    {
        if (argc >= 1)   // registerMediator(mediator): every mediator, a class check first
            release_duplicate_mediator(view, avm::remove_kind(reinterpret_cast<avm::ScriptObject *>(argv[1])));
    });
    return true;
}

// Runs before View.registerMediator(mediator)
void LeakCleaner::release_duplicate_mediator(avm::ScriptObject *view, avm::ScriptObject *mediator)
{
    if (!active(LOGS) || !ours(view) || !ours(mediator) || !is_class(mediator, "LogWindowMediator"))
        return;
    // registerMediator returns without a word when mediatorMap[name] is set: only then
    avm::ScriptObject *map = as_object(read_slot(view, "mediatorMap"));
    const Atom name = read_slot(mediator, "mediatorName");
    if (!ours(map) || !is_string_atom(name))
        return;
    avm::Multiname mn = *m_public_mn;
    mn.name = reinterpret_cast<avm::String *>(name & ~Atom(7));
    avm::ScriptObject *registered = as_object(flash_stuff::get_property(map, &mn));
    if (!registered || registered == mediator || !is_class(registered, "LogWindowMediator"))
        return;
    if (uint32_t on_remove = method_of(mediator, "onRemove"))
    {
        mediator->call(on_remove);
        count(LOGS, 1);
    }
}

// ---- particles: lock markers ----

bool LeakCleaner::hook_lock_views(const char **why)
{
    avm::VTable *ivtable = instance_vtable("LockDisplay3D", why);
    if (!ivtable)
        return false;
    if (!m_layout.member(ivtable->traits, "_views", GameLayout::FIELD)
        || !m_layout.member(ivtable->traits, "hideLock", GameLayout::METHOD))
    {
        *why = "LockDisplay3D members not found";
        return false;
    }
    avm::MethodEnv *env = hookable(ivtable, "map", why, GameLayout::SETTER);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *display, uint32_t, uintptr_t *)
    {
        dispose_lock_views(display);
    });
    return true;
}

// Runs before LockDisplay3D.set map(map) (each map change), which drops the cache (_views:
// lock type -> ParticleGroup clone)
void LeakCleaner::dispose_lock_views(avm::ScriptObject *display)
{
    if (!active(PARTICLES) || !ours(display) || !is_class(display, "LockDisplay3D"))
        return;
    std::vector<avm::ScriptObject *> views;
    if (!dictionary_values(as_object(read_slot(display, "_views")), views) || views.empty())
        return;
    // the shown clone leaves the display first: disposed while shown, it would take its parent
    // away from the setter's own hideLock() (parent.removeChild). A second hideLock() does nothing.
    const uint32_t hide = method_of(display, "hideLock");
    if (!hide)
        return;
    display->call(hide);
    for (avm::ScriptObject *group : views)
    {
        if (!installed())
            return;
        if (!ours(group) || !is_class(group, "ParticleGroup"))
            continue;
        if (uint32_t dispose = method_of(group, "dispose"))
        {
            group->call(dispose);   // its own animator and meshes; the shared geometry stays
            count(PARTICLES, 1);
        }
    }
}

// ---- downloads ----

// Try counters and lazy loaders: either one is cleaned without the other
bool LeakCleaner::resolve_downloads()
{
    const char *why = nullptr;
    const bool tries = hook_download_tries(&why);
    if (!tries)
        utils::log("[cleaner: downloads] not cleaned: download try counters ({})\n", why);
    const bool lazy = hook_lazy_loaders(&why);
    if (!lazy)
        utils::log("[cleaner: downloads] not cleaned: lazy loaders ({})\n", why);
    const bool unload = hook_unload_list(&why);
    if (!unload)
        utils::log("[cleaner: downloads] not cleaned: unload list ({})\n", why);
    return tries || lazy || unload
               ? ready(DOWNLOADS)
               : disable(DOWNLOADS, "neither FileCollectionFinisher, NewLazyFileCollectionLoader nor UnloadFinisherProxy found");
}

bool LeakCleaner::hook_download_tries(const char **why)
{
    avm::VTable *finisher = instance_vtable("FileCollectionFinisher", why);
    if (!finisher)
        return false;
    avm::VTable *file = instance_vtable("FileVO", why);
    if (!file)
        return false;
    if (!m_layout.member(finisher->traits, "_fileVO", GameLayout::FIELD)
        || !m_layout.member(file->traits, "numTries", GameLayout::FIELD))
    {
        *why = "FileCollectionFinisher or FileVO members not found";
        return false;
    }
    // private, inherited by every finisher class (one method id)
    avm::MethodEnv *env = hookable(finisher, "handleFileLoad", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *finisher, uint32_t, uintptr_t *)
    {
        if (!active(DOWNLOADS) || !ours(finisher))
            return;
        avm::ScriptObject *file = as_object(read_slot(finisher, "_fileVO"));
        if (!ours(file) || !is_class(file, "FileVO"))
            return;
        const Atom tries = read_slot(file, "numTries");
        if ((tries & 7) == 6 && (intptr_t(tries) >> 3) > 0 && write_slot(file, "numTries", int_atom(0)))
            count(DOWNLOADS, 1);
    });
    return true;
}

bool LeakCleaner::hook_lazy_loaders(const char **why)
{
    avm::VTable *loader = instance_vtable("NewLazyFileCollectionLoader", why);
    if (!loader)
        return false;
    if (!m_layout.member(loader->traits, "_onRemoveCallback", GameLayout::FIELD))
    {
        *why = "NewLazyFileCollectionLoader._onRemoveCallback not found";
        return false;
    }
    avm::VTable *proxy = instance_vtable("AssetsProxy", why);
    if (!proxy)
        return false;
    if (!m_layout.member(proxy->traits, "onRemoveNewLazyFileCollectionLoaderCallback", GameLayout::METHOD))
    {
        *why = "AssetsProxy.onRemoveNewLazyFileCollectionLoaderCallback not found";
        return false;
    }
    avm::MethodEnv *env = hookable(loader, "assetLoaded", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *loader, uint32_t, uintptr_t *) { drop_lazy_loader(loader); });
    return true;
}

// Runs before NewLazyFileCollectionLoader.assetLoaded() (its download succeeded): the loader's own
// onRemove callback, AssetsProxy.onRemoveNewLazyFileCollectionLoaderCallback(loader) (delete
// _lazyLoaderObjects[loader]), as a failed download calls it. The file collection's callback keeps
// the loader alive through assetLoaded() and the callbacks it runs.
void LeakCleaner::drop_lazy_loader(avm::ScriptObject *loader)
{
    if (!active(DOWNLOADS) || !ours(loader))
        return;
    avm::MethodEnv *env = nullptr;
    avm::ScriptObject *proxy = closure_receiver(as_object(read_slot(loader, "_onRemoveCallback")), &env);
    if (!proxy || !ours(proxy) || !is_class(proxy, "AssetsProxy"))
        return;
    const uint32_t remove = method_of(proxy, "onRemoveNewLazyFileCollectionLoaderCallback");
    if (!remove || env != proxy->vtable->methods[remove])
        return; // another callback
    proxy->call(remove, loader);   // a typed parameter: the object itself
    count(DOWNLOADS, 1);
}

bool LeakCleaner::hook_unload_list(const char **why)
{
    avm::VTable *proxy = instance_vtable("UnloadFinisherProxy", why);
    if (!proxy)
        return false;
    const auto &finishers = m_layout.classes("DefaultFinisher");
    if (!m_layout.member(proxy->traits, "data", GameLayout::FIELD) || finishers.empty()
        || !m_layout.member(finishers.front(), "_data", GameLayout::FIELD))
    {
        *why = "UnloadFinisherProxy.data or DefaultFinisher._data not found";
        return false;
    }
    avm::MethodEnv *env = hookable(proxy, "addFinisher", why);
    if (!env)
        return false;
    hook_before(env, [this](avm::ScriptObject *proxy, uint32_t, uintptr_t *) { prune_unload_list(proxy); });
    return true;
}

// The list's own Vector removeAt(index), checked once: one parameter, an int (uint) or a Number
bool LeakCleaner::find_remove_at(avm::ScriptObject *list)
{
    m_unload.list_vtable = list->vtable;
    m_unload.remove_at = 0;
    const uint32_t index = method_of(list, "removeAt");
    avm::MethodEnv *env = index ? list->vtable->methods[index] : nullptr;
    avm::MethodSignature *sig = env && env->method_info ? flash_stuff::get_method_signature(env->method_info) : nullptr;
    avm::Traits *param = sig && sig->param_count == 1 ? sig->paramTraits(1) : nullptr;
    const uint8_t type = param ? param->builtinType : avm::BUILTIN_none;
    if (type != avm::BUILTIN_int && type != avm::BUILTIN_uint && type != avm::BUILTIN_number)
    {
        utils::log("[cleaner: downloads] not cleaned: unload list (Vector removeAt {})\n",
                   !env ? "not found" : "has another signature");
        m_unload.off = true;
        return false;
    }
    m_unload.remove_at = index;
    m_unload.number_index = type == avm::BUILTIN_number;
    return true;
}

// Runs before UnloadFinisherProxy.addFinisher(): the DefaultFinishers its list (Proxy.data, a
// Vector.<FileCollectionFinisher>) holds that were disposed already (_data null; a finisher keeps
// its data until dispose()) leave it, from the last one back, so the indices stay right.
void LeakCleaner::prune_unload_list(avm::ScriptObject *proxy)
{
    if (!active(DOWNLOADS) || m_unload.off || !ours(proxy))
        return;
    avm::ScriptObject *list = as_object(read_slot(proxy, "data"));
    std::vector<Atom> items;
    if (!list || !ours(list) || !vector_atoms(list, items))
        return;
    std::vector<uint32_t> disposed;
    for (uint32_t i = 0; i < items.size(); i++)
    {
        avm::ScriptObject *finisher = as_object(items[i]);
        if (finisher && ours(finisher) && is_class(finisher, "DefaultFinisher")
            && read_slot(finisher, "_data") == NULL_ATOM)
            disposed.push_back(i);
    }
    if (disposed.empty())
        return;
    if (list->vtable != m_unload.list_vtable && !find_remove_at(list))
        return;
    for (auto it = disposed.rbegin(); it != disposed.rend(); ++it)
    {
        uintptr_t index = *it;
        if (m_unload.number_index)
        {
            const double d = *it;
            std::memcpy(&index, &d, sizeof(index));
        }
        list->call(m_unload.remove_at, index);
    }
    count(DOWNLOADS, disposed.size());
}

// ---- sounds ----

bool LeakCleaner::resolve_sounds()
{
    auto &f = m_sounds;
    f.resolved = true;
    const char *why = nullptr;
    avm::ScriptObject *audio = class_object("AudioManager", &why);
    if (!audio)
        return disable(SOUNDS, why);
    if (!slot_name(audio, "currentlyPlayingStackingSounds"))
        return disable(SOUNDS, "AudioManager.currentlyPlayingStackingSounds not found");
    if (!(f.remove_index = method_of(audio, "removeLoop")))   // static
        return disable(SOUNDS, "AudioManager.removeLoop not found");
    // SoundChannel.position, read only on SoundChannels
    if (!(f.position_mn = m_game.m_const_pool->find_public("", "position")))
        return disable(SOUNDS, "public 'position' not found");
    f.audio = audio;
    return ready(SOUNDS);
}

// The channels of finished sounds out of AudioManager.currentlyPlayingStackingSounds: those whose
// position is the same as at the last pass (15 s before)
void LeakCleaner::prune_sounds()
{
    auto &f = m_sounds;
    if (!active(SOUNDS) || !m_game.m_main)
        return;
    if (!f.resolved && !resolve_sounds())
        return;
    if (!f.audio || !ours(f.audio))
        return;

    std::unordered_map<avm::ScriptObject *, double> positions;
    std::vector<avm::ScriptObject *> finished;
    for (avm::ScriptObject *channel : vector_objects(as_object(read_slot(f.audio, "currentlyPlayingStackingSounds"))))
    {
        if (!ours(channel))
            continue;
        if (channel->vtable->traits != f.channel_traits)
        {
            // flash.media::SoundChannel (final): position is its getter, on anything else the VM throws
            avm::Traits *t = channel->vtable->traits;
            if (t->name() != "SoundChannel" || !t->ns || t->ns->get_uri() != "flash.media")
                continue;
            f.channel_traits = t;
        }
        double position = 0;
        if (!avm::number_of(flash_stuff::get_property(channel, f.position_mn), &position))
            continue;
        auto last = f.positions.find(channel);
        if (last != f.positions.end() && last->second == position && finished.size() < 1000)
            finished.push_back(channel);
        else
            positions.emplace(channel, position);
    }
    f.positions = std::move(positions);

    // removeLoop(channel): takes it (and its pattern id) out of the list, stop() (done already)
    for (avm::ScriptObject *channel : finished)
    {
        f.audio->call(f.remove_index, channel);   // isFadeOut: its default, false
        if (!installed())
            return;
    }
    count(SOUNDS, finished.size());
}
