#ifndef LEAK_CLEANER_H
#define LEAK_CLEANER_H

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "avm.h"
#include "game_layout.h"

class Darkorbit;

// Works around memory leaks of the game client: objects the game stopped using but left
// registered on something long-lived (a singleton, a static signal, a shared geometry, material or
// animation node, ...), so they and everything they reference stay alive until the map is left or
// the game is reloaded. Everything runs on the game thread and releases them with the game's own
// methods, at the moment the game throws them away.
//
// Each leak has its own part, named in the logs:
//   [cleaner] ready: <parts>
//   [cleaner: <part>] <what it released in the last minute> (<total> in total)
//   [cleaner: <part>] disabled: <reason>      the game changed, the part stays off
class LeakCleaner
{
public:
    explicit LeakCleaner(Darkorbit &game) : m_game(game) { reset(); }

    // a new game (install): forget everything, resolve again on the next tick
    void reset();

    // game thread, from the GUI timer hook. Calls into the VM: a collection may uninstall us
    // meanwhile (free_chunk), the caller must check that afterwards.
    void tick();

    friend class FrameLimiter;   // uses the lookups and hooks below

private:
    enum Part
    {
        SHIPS, MARKERS, PARTICLES, CANNONS, MESHES, MODELS, MATERIALS, LIGHTS, ZONES, RENDERS,   // 3D
        TOOLTIPS, COUNTDOWNS, LISTS, NEWS, FEATURES, LOGS,                                      // UI
        TWEENS, DOWNLOADS, SOUNDS, PART_COUNT
    };

    struct Stats
    {
        const char *name;
        const char *verb;       // "<verb> <n> <what>"
        const char *what;
        bool ready = false;
        bool disabled = false;
        uint64_t pending = 0;   // released since the last log
        uint64_t total = 0;
    };

    static const Stats DEFAULT_STATS[PART_COUNT];
    Stats m_stats[PART_COUNT];
    bool m_resolved = false;
    GameLayout m_layout;              // the game's classes and members, by name or structure
    bool m_layout_resolved = false;
    uint64_t m_last_prune = 0;
    uint64_t m_last_log = 0;
    bool m_debug = false;   // TANOS_DEBUG: a line per part with its totals instead of one summary line

    bool installed() const;
    bool active(Part part) const { return !m_stats[part].disabled && installed(); }
    bool ours(avm::ScriptObject *obj) const;   // an object of the game's GC
    bool disable(Part part, const char *why);  // logs the reason, always false
    bool ready(Part part);                     // always true
    void count(Part part, uint64_t n);
    void log_released(uint64_t now);

    using HookFn = std::function<void(avm::ScriptObject *self, uint32_t argc, uintptr_t *argv)>;

    // the hookable MethodEnv of a method in this vtable (a class' for statics, the instance
    // vtable otherwise): nullptr and *why if not found or already hooked
    avm::MethodEnv *hookable(avm::VTable *vtable, const char *method, const char **why,
                             GameLayout::Kind kind = GameLayout::METHOD);
    // the class object / instance vtable of a game class (see m_layout): nullptr and *why if not found
    avm::ScriptObject *class_object(const char *class_name, const char **why);
    avm::VTable *instance_vtable(const char *class_name, const char **why);
    // run fn(this) right before every call of env (the original runs afterwards)
    void hook_before(avm::MethodEnv *env, HookFn fn);
    using SkipFn = std::function<bool(avm::ScriptObject *self, uint32_t argc, uintptr_t *argv)>;
    // a method that returns void: when fn(this) returns true, the game's own call is skipped.
    // False (not hooked) and *why for a method that returns something
    bool hook_skip_if(avm::MethodEnv *env, SkipFn fn, const char **why);
    // hook_before() a method of each class (whose instances declare these fields): the classes not
    // as expected are logged and left out, the part is disabled if none is left (optional: one
    // half of a part, only logged; the caller sets the part ready or disabled)
    bool hook_classes(Part part, std::initializer_list<std::pair<const char *, const char *>> class_methods,
                      std::initializer_list<const char *> fields, const HookFn &fn, bool optional = false);

    // Value of / write to a var or const obj's class (or a base class) declares, by name
    Atom read_slot(avm::ScriptObject *obj, const char *name);
    bool write_slot(avm::ScriptObject *obj, const char *name, Atom value);
    avm::Multiname *slot_name(avm::ScriptObject *obj, const char *name);
    avm::Multiname *own_field(avm::ScriptObject *obj, uint16_t position);
    // vtable index of a method of obj's class (0: none)
    uint32_t method_of(avm::ScriptObject *obj, const char *name);
    // obj's class is exactly this one
    bool is_class(avm::ScriptObject *obj, const char *class_name);
    // elements of a Vector.<SomeClass>: all its atoms, or its objects
    bool vector_atoms(avm::ScriptObject *vec, std::vector<Atom> &out);
    std::vector<avm::ScriptObject *> vector_objects(avm::ScriptObject *vec);

    // The lookups above run for every object the hooks see. Cached by VM pointer (Traits or
    // VTable) and name: a string literal, its address is the key. Dropped whenever the VM frees
    // memory (avm::cache_generation), like the lib's other VM pointer caches.
    using LookupKey = std::pair<const void *, const char *>;
    struct LookupHash
    {
        size_t operator()(const LookupKey &k) const
        {
            return std::hash<const void *>()(k.first) * 31 + std::hash<const void *>()(k.second);
        }
    };
    template <typename T>
    using LookupCache = std::unordered_map<LookupKey, T, LookupHash>;
    LookupCache<avm::Multiname *> m_slot_names;   // nullptr: no such slot
    LookupCache<uint32_t> m_method_indices;       // 0: no such method
    LookupCache<bool> m_class_checks;
    uint32_t m_cache_generation = 0;
    void check_caches();
    // the object values of a flash.utils.Dictionary (its hashtable read directly, checked);
    // false if it isn't one as expected
    bool dictionary_values(avm::ScriptObject *dict, std::vector<avm::ScriptObject *> &out);

    // tooltips: the game never unregisters the tooltips of action bar elements it throws away,
    // the TooltipControl singleton keeps them (and their whole display tree) forever. Every 15 s
    // remove the tooltips of objects that left the stage: each hook's own suicide(), then the
    // list without them (what removeToolTip does, in one pass over the list). The same for the
    // sticky tooltips (help texts) of the video windows (story and wave messages): every window
    // registers one on itself, and the windows the game throws away keep theirs. Only video
    // windows there: the help texts of the other windows must survive while they are closed.
    struct TooltipList
    {
        const char *field;                        // TooltipControl.<field>: an Array of hooks
        const char *hook_class;
        avm::Multiname *list_mn = nullptr;
        uint32_t get_target_index = 0;            // vtable index of <hook_class>.getTargetObject
        uint32_t suicide_index = 0;               // vtable index of <hook_class>.suicide
        avm::Traits *only_targets = nullptr;      // prune only targets of this class (or subclasses)
    };
    bool resolve_tooltips();
    void prune_tooltips();
    const char *prune_tooltip_list(TooltipList &l);
    struct
    {
        avm::ScriptObject *control = nullptr;     // TooltipControl._instance (lives in a static)
        avm::Multiname *stage_mn = nullptr;       // public DisplayObject.stage
        TooltipList lists[2] = { { "toolTipsList", "ToolTipHook" }, { "stickyToolTipsList", "StickyToolTipHook" } };
    } m_tooltips;

    // ships: ShipUpgradeDisplay (upgrade icons in a ship's HUD) subscribes to the map's
    // lockManager.targetChanged and never unsubscribes: every ship that dies stays alive with its
    // HUD, traits and 3D model until the map is left. Every 15 s remove the listeners of displays
    // whose ship left the map with the game's own Slot.remove().
    bool resolve_ships();
    void prune_ship_listeners();
    // the Slots of an osflash Signal (its SlotList walked; none if it isn't one as expected)
    std::vector<avm::ScriptObject *> signal_slots(avm::ScriptObject *signal);
    // the receiver of a Slot's listener when it is a bound method, and the MethodEnv it calls
    // (nullptr for any other listener)
    avm::ScriptObject *slot_receiver(avm::ScriptObject *slot, avm::MethodEnv **env);
    // the same for a Function: a bound method's receiver and MethodEnv, nullptr for any other one
    avm::ScriptObject *closure_receiver(avm::ScriptObject *closure, avm::MethodEnv **env);

    // lists: setting a name of a component of the game's UI framework registers it in
    // UIInstanceRepository under that name, and only dispose() unregisters it, by the name it has
    // then. A component renamed after it registered (every list item renderer: a generated name
    // first, its template's name after) keeps its old entry forever, and windows rebuilt without
    // disposing their lists (expedition, monthly deluxe, ...) leave all their renderers, with
    // labels, buttons and bitmaps, pinned there. Every 15 s clear the entries whose key is no
    // longer the name of their component, for components off the stage (repository[key] = null:
    // the repository counts null as no entry; unregister() would go by the current name).
    bool resolve_lists();
    void prune_list_items();
    bool dictionary_entries(avm::ScriptObject *dict, std::vector<std::pair<Atom, Atom>> &out);
    // key and value atoms of a plain Object's dynamic properties; false if it isn't one as expected
    bool object_entries(avm::ScriptObject *obj, std::vector<std::pair<Atom, Atom>> &out);
    bool hashtable_entries(uintptr_t table, std::vector<std::pair<Atom, Atom>> &out);
    bool is_display_object(avm::ScriptObject *obj);
    struct
    {
        avm::ScriptObject *repository_class = nullptr;   // UIInstanceRepository (class object)
        avm::Multiname *stage_mn = nullptr;              // public DisplayObject.stage
        avm::Multiname *name_mn = nullptr;               // public DisplayObject.name
        bool resolved = false;
    } m_lists;

    // news: CommandCenterNewsRepository parses the news XML again on every reload: the news by name
    // are replaced, but the lists of news per event type (_eventBasedNewsByType) get every news
    // pushed again, a full set of duplicate definitions (with their XML) per reload. Before each
    // parseNews() give it a new empty map: the parse fills it from the new XML.
    bool resolve_news();

    // features: every hero init (map change, revive) the features menu runs a new
    // FeatureInitCommand for the space search item, which adds its onSpaceSearchChanged to the
    // changed signals of the three space search data objects (they live as long as the game) and
    // never removes it: every revive leaves one more command listening, and each change of that
    // data runs all of them (each one updates the menu's red dot). Before onSpaceSearchChanged() of
    // a command that still listens, remove the other commands' listeners from its signals with the
    // game's own Slot.remove(): one is left.
    // The battle pass window also gets all its data again on every hero init, and adds it to the old:
    // - BattlePassUIData.updateInfo() parses every quest again into _objectives (99 a revive), the
    //   list every condition update searches. Emptied before each updateInfo().
    // - a row of the key exchange list (BattlePassExchangeDataAssigner) adds a new reward picture
    //   over the old one (30 a revive). Before it does, the old ones leave the row, with the game's
    //   own MovieClipUtils.removeDisplayObject().
    // - the slide show of a reward with several items runs on after it left its row: each picture's
    //   timer and tweens start the next, and keep it alive. Its next step is skipped, which ends it.
    bool resolve_features();
    bool hook_feature_listeners(const char **why);
    void drop_duplicate_feature_listeners(avm::ScriptObject *command);
    bool hook_battle_pass_quests(const char **why);
    void clear_battle_pass_quests(avm::ScriptObject *data);
    bool hook_reward_pictures(const char **why);
    void remove_old_pictures(avm::ScriptObject *row);
    bool slide_show_dropped(avm::ScriptObject *show);
    struct
    {
        uint32_t handler_index = 0;               // vtable index of FeatureInitCommand.onSpaceSearchChanged
        uint32_t remove_index = 0;                // vtable index of Slot.remove
        avm::Multiname *length_mn = nullptr;      // Vector.length
        avm::Multiname *parent_mn = nullptr;      // DisplayObject.parent
        avm::Multiname *children_mn = nullptr;    // DisplayObjectContainer.numChildren
        avm::ScriptObject *clip_utils = nullptr;  // MovieClipUtils
        uint32_t remove_clip_index = 0;           // its removeDisplayObject
    } m_features;

    // logs (log window mediators): every hero init (each map change) registers a new LogWindowMediator. PureMVC
    // ignores a mediator whose name is registered already, but the new one's constructor has added
    // its listeners to the game's log window, which then keeps every one of them. Before
    // View.registerMediator() of a LogWindowMediator whose name is taken by another one, call the
    // new one's own onRemove(): it takes its listeners off the window (only its own).
    bool hook_log_mediators(const char **why);
    void release_duplicate_mediator(avm::ScriptObject *view, avm::ScriptObject *mediator);
    avm::Multiname *m_public_mn = nullptr;   // a public QName: copied with another name for map lookups

    // particles (lock markers): LockDisplay3D caches a clone of the lock marker particles per lock type, and every
    // map change (set map) starts a new cache without disposing the old one. The clones share the
    // global marker's geometries and materials, which keep them registered. Before set map, hide
    // the shown marker (the setter's own first step, hideLock()) and dispose every cached clone.
    bool hook_lock_views(const char **why);
    void dispose_lock_views(avm::ScriptObject *display);

    // downloads (not a leak): the file collection counts a file's download tries on the file's
    // entry (FileVO.numTries) and never resets it, also after a successful download. Models that
    // are disposed when unused are downloaded again after map changes, so in a long run the count
    // passes the 5 tries and the next failed download of that file is final: no retry, and a ship
    // stays a 2D placeholder until the game reloads. Before the finisher handles a successful
    // download (handleFileLoad), set the count back to 0.
    // And a leak: AssetsProxy.lazyLoad() keeps each NewLazyFileCollectionLoader it makes in
    // _lazyLoaderObjects with the loader as the key, but looks loaders up by the asset's key (never
    // found: every call makes a new one), and only a failed download takes the entry out
    // (onRemoveNewLazyFileCollectionLoaderCallback). Every loader whose download succeeded stays for
    // the session (the 2D client: ~200 an hour). Optional: before its assetLoaded(), take its entry
    // out with that same callback (nothing reads the entries).
    bool resolve_downloads();
    bool hook_download_tries(const char **why);
    bool hook_lazy_loaders(const char **why);
    void drop_lazy_loader(avm::ScriptObject *loader);
    // And the unload list: with Settings.unloadResources (on by default) every finished download is
    // added to UnloadFinisherProxy's list, which only a map change empties (disposing each). A 3D
    // model's finisher (DefaultFinisher, GeometryLoader) is added and disposed right away, so the
    // list keeps disposed records: ~700 an hour while the ship stays on one map. Its second dispose
    // at the map change does nothing (the file collection stopped listening at the first). Optional:
    // before addFinisher(), take the disposed DefaultFinishers out with the list's own removeAt().
    bool hook_unload_list(const char **why);
    void prune_unload_list(avm::ScriptObject *proxy);
    bool find_remove_at(avm::ScriptObject *list);
    struct
    {
        bool off = false;                 // not cleaned (logged)
        avm::VTable *list_vtable = nullptr;
        uint32_t remove_at = 0;           // vtable index of the list's Vector removeAt(index)
        bool number_index = false;        // removeAt(index:Number) rather than int
    } m_unload;

    // sounds: AudioManager.playSoundEffect() pushes every sound it plays that isn't unique onto its
    // static currentlyPlayingStackingSounds, and only a one-shot played with checkCount false
    // (param6) gets the SOUND_COMPLETE listener that takes it out again. The hero's own laser and
    // rocket sounds pass true: one SoundChannel per shot stays in the list until the next map change
    // (AudioManager.cleanup() in ScreenManager's map setter). Only with sound effects on. Every
    // 15 s, the game's own AudioManager.removeLoop() for the channels whose position didn't move
    // since the last pass (a finished sound; a playing or looping one moves).
    bool resolve_sounds();
    void prune_sounds();
    struct
    {
        bool resolved = false;
        avm::ScriptObject *audio = nullptr;           // AudioManager$ (statics)
        uint32_t remove_index = 0;                    // vtable index of AudioManager.removeLoop (static)
        avm::Multiname *position_mn = nullptr;        // SoundChannel.position (public getter)
        avm::Traits *channel_traits = nullptr;        // flash.media::SoundChannel, once seen
        std::unordered_map<avm::ScriptObject *, double> positions;   // the last pass' channels
    } m_sounds;

    struct
    {
        avm::ScriptObject *screen = nullptr;      // ScreenManager (checked)
        uint32_t handler_index = 0;               // vtable index of ShipUpgradeDisplay.handleLockChanged
        uint32_t remove_index = 0;                // vtable index of Slot.remove
    } m_ships;

    // ships (2D): the 2D client keeps dead ships in two more places. Each one is optional, cleaned
    // every 15 s after the HUD listeners:
    // - DamageEffect2D counts the damage clips shown on each entity in a static Dictionary with
    //   strong keys (shipDamageLookUp): +1 per clip, -1 when it ends, and the key is never deleted.
    //   Every entity ever hit near the hero stays alive with everything it owns. Remove the keys of
    //   entities that left the map with the game's own DictionaryExtensions.remove(): the game
    //   reads a missing key as 0, and checks it for null before counting down.
    // - Ship2D (a ship's 2D view) adds its updateFloating to the static Settings.hoverShips.changed
    //   and its disposeView() never removes it (Ship3D's does): every 2D ship view ever made keeps
    //   its ship. Remove the listeners of views whose ship left the map with Slot.remove().
    void resolve_2d_ships();
    void prune_damage_counts();
    void prune_hover_listeners();
    struct
    {
        bool resolved = false;
        avm::ScriptObject *damage_class = nullptr;   // DamageEffect2D$ (statics); nullptr: not cleaned
        avm::ScriptObject *dictionaries = nullptr;   // DictionaryExtensions$ (statics)
        uint32_t remove_key_index = 0;               // vtable index of DictionaryExtensions.remove (static)
        avm::ScriptObject *settings = nullptr;       // Settings$ (statics); nullptr: not cleaned
        uint32_t floating_index = 0;                 // vtable index of Ship2D.updateFloating
    } m_ships2d;

    // tweens: GreenSock 11 (bundled with the game) takes a finished tween out of its timeline's
    // list but leaves the tween's own nextNode/prevNode pointing at its old neighbours. Whatever
    // keeps one finished tween keeps those alive, they keep theirs, ... and each tween its
    // onComplete closure: one idle ship's MoveTrait tween holds a chain of dead ships until the map
    // is left. Right before TweenLite.collectRetiredTweens (after the frame's rendering, the only
    // time GreenSock walks old links) clear the links of the finished tweens in masterList and of
    // the finished tweens they lead to.
    // And in 2D: StandartViewContainer.dispose() (a map asset leaves) kills the tweens of its views
    // but not the timelines its FactoryTweens built around them. A looping one (repeat -1) stays in
    // the root timeline for good, with its nested timelines: ~30 an hour on BL maps. Kill them
    // first, as FactoryTween.reset() does.
    // And map background elements (UberBackgroundElement2D: planets, event objects such as the
    // winter ice asteroids, also in the 3D client's background) never dispose the view they load:
    // unloadView() only takes it off the screen, so at every map reload (a map change or a revive)
    // each animated one leaves its looping timelines on the root timeline, with their Starling views
    // (12 per reload on winter maps, played every frame). Optional: before unloadView(), dispose it.
    bool resolve_tweens();
    bool hook_retired_tweens(const char **why);
    bool hook_asset_timelines(const char **why);
    bool hook_background_views(const char **why);
    void unlink_retired_tweens();
    void kill_asset_timelines(avm::ScriptObject *container);
    void dispose_background_view(avm::ScriptObject *element);
    avm::ScriptObject *m_tween_lite = nullptr;    // TweenLite$ (class object: the statics)

    // ships (views): away3d (bundled with the game) PrefabView3D.playAnimation() listens for
    // PLAYBACK_COMPLETE on the node animator.play() returns. That node belongs to the model's
    // animation set, which every view of the model shares, and the listener only goes away when
    // the animation completes: never for the looping idle animation. Every ship view ever shown
    // stays alive (meshes, materials) while its model is loaded. Before PrefabView3D.dispose()
    // remove the view's listener from the nodes of its animators' animation sets.
    // And the HUD view of a warning effect (low HP, radiation: AlertEffect2D) is added to the HUD
    // container when the effect starts. When it ends, the effects manager calls the view's
    // disposeView() and drops it, but nothing takes it off the container: unlike the other effect
    // views (AbstractEffect2D) it doesn't remove itself. The empty Sprite stays on the HUD for
    // good, and through it its AlertEffect, one pair per warning. Before disposeView(), take the
    // view off its parent (the game's MovieClipUtils.removeDisplayObject).
    // And a scatter laser effect (ScatterLaserEffect3D), made at max 3D effects quality only, adds
    // its handleQualityChanged to the static Settings3D.effects.max.changed, and its disposeView()
    // never removes it: every one keeps its ship's 3D view for the session. Before disposeView(),
    // Slot.remove() its listener.
    // And a ship's HUD (ShipHUD) keeps the view it shows for a trait (the P.E.T. Locator gear's
    // arrow over the hero) in a strong Dictionary, trait -> view. traitRemoved() takes the view off
    // and disposes it but never deletes the key: every Locator gear selection leaves its trait, view
    // (2 MovieClips) and effect on the hero's HUD until the map reloads (about one a minute on 5-4,
    // where the bot keeps choosing the gear). Before traitAdded(), delete the keys of the traits no
    // longer on the ship with the game's own DictionaryExtensions.remove().
    bool resolve_views();   // all hooks optional, never disables ships
    bool hook_ship_views(const char **why);
    void release_view_listeners(avm::ScriptObject *view);
    bool hook_alert_views(const char **why);
    bool hook_scatter_lasers(const char **why);
    void release_scatter_listener(avm::ScriptObject *effect);
    bool hook_hud_trait_views(const char **why);
    void drop_removed_trait_views(avm::ScriptObject *hud);
    struct
    {
        avm::Multiname *handler_mn = nullptr;     // PrefabView3D.handleAnimPlaybackComplete (private)
        avm::ScriptObject *event_class = nullptr; // AnimationStateEvent$ (PLAYBACK_COMPLETE)
        avm::ScriptObject *clip_utils = nullptr;  // MovieClipUtils (class object: statics)
        uint32_t remove_index = 0;                // vtable index of MovieClipUtils.removeDisplayObject
        avm::ScriptObject *settings3d = nullptr;  // Settings3D$ (statics); nullptr: scatter lasers not cleaned
        uint32_t quality_index = 0;               // vtable index of ScatterLaserEffect3D.handleQualityChanged
        avm::ScriptObject *dictionaries = nullptr; // DictionaryExtensions$ (statics); nullptr: HUD trait views not cleaned
        uint32_t remove_key_index = 0;            // vtable index of DictionaryExtensions.remove (static)
    } m_views;

    // materials: PrefabMaterialManager (one per 3D model in use) builds a prototype material only
    // to ask its texture types. The material subscribes to three static Settings3D signals, and the
    // manager's dispose() drops it without disposing it: every manager ever created leaves a
    // material with its shader passes behind. Dispose the prototype right before
    // PrefabMaterialManager.dispose().
    bool resolve_materials();
    void dispose_material_prototype(avm::ScriptObject *manager);

    // markers: OutOfRangeEffect3D (the markers shown when attacking out of range) makes up to
    // three marker meshes per event on its static shared plane and takes them off the screen
    // after 2 s (removeAndCount) without disposing them: each stays registered with the static
    // geometry and the shared material forever. Dispose the marker right before removeAndCount().
    // The effect also puts an empty marker container on the game world and itself on the map
    // view's updatables; the last marker's removeAndCount() takes the container off again. When the
    // per-type marker limit is reached, the effect adds none, so nothing takes it off: the next map
    // change drops the effect from the updatables and the empty container stays on the game world
    // for good (~20 an hour in gates). Before MapView3D.load() (the map change), dispose the empty
    // containers of the effects it drops. Without a map change (hours on one map) the effect stays
    // on the updatables, its empty container moved with the hero every frame (~10 an hour on 5-4).
    // Optional: every 15 s, take the effects whose container was empty at the last pass too (their
    // markers are gone after 2.7 s) off the updatables (removeUpdatable) and dispose the container.
    bool resolve_markers();
    void dispose_marker(avm::ScriptObject *mesh);
    bool hook_empty_limiters(const char **why);
    void drop_empty_limiters(avm::ScriptObject *view);
    avm::ScriptObject *empty_limiter(avm::ScriptObject *effect);
    void prune_range_effects();
    struct
    {
        bool resolved = false;
        bool off = false;                            // not cleaned (logged)
        avm::ScriptObject *map = nullptr;            // the map at the last pass (compared, never read)
        uint32_t remove_index = 0;                   // vtable index of MapView3D.removeUpdatable
        std::unordered_set<avm::ScriptObject *> seen;   // empty effects at the last pass (compared, never read)
    } m_range_effects;

    // markers (2D): OutOfRangeEffect2D shows its markers on the hero's view, but puts its own view
    // on the effects layer and its position handler on the hero's position.changed, and only its
    // disposeView() takes them off. The effect is one-shot, so the effects manager doesn't keep the
    // view, and nothing ever calls it: every out of range event leaves a view on the hero's signal
    // and on the layer, with its target ship. Optional: every 15 s, disposeView() the views that
    // were on the hero's signal at the last pass too (their markers are gone after 2.7 s).
    void prune_range_views();
    struct
    {
        bool resolved = false;
        bool off = false;                            // not cleaned (logged)
        avm::Multiname *hero_mn = nullptr;           // Map.hero (getter)
        avm::ScriptObject *hero = nullptr;           // the hero at the last pass (compared, never read)
        uint32_t handler_index = 0;                  // vtable index of handlePositionChanged
        uint32_t dispose_index = 0;                  // vtable index of disposeView
        std::unordered_set<avm::ScriptObject *> seen;   // views on the signal at the last pass (compared, never read)
    } m_range_views;

    // lights: away3d's materials listen to the shared light picker for light changes through their
    // passes, and dispose() misses some of these listeners: the disposed material stays alive with
    // its passes. Right before MaterialBase.dispose():
    // - MultiPassMaterialBase (EntityXRayMaterial: ships drawn with the x-ray shader) never stops
    //   its own listener: clear lightPicker (its setter removes the listener). Its effects pass'
    //   method passes (the outline of the x-ray shader) are not always in its own pass list either
    //   (about 15 an hour in the Eternal Blacklight gate): dispose those as below;
    // - SinglePassMaterialBase (EntityBasicMaterial) disposes only the passes it last rendered
    //   with. The passes of its shader methods (outline) get the light picker when the shader is
    //   compiled, so a material never rendered since (the material managers' prototypes) leaves
    //   them registered: dispose its screen pass' method passes that are not in its own list.
    // And any material: a shader method removed from it (the outline an effect adds to a ship's
    // material, removed when the effect ends) keeps its passes on the light picker, and through
    // them the material. Right before ShaderMethodSetup.removeMethod(), clear their light picker.
    // And the particle templates: ParticlesLoader gives the particle light picker to the materials
    // of a template's light meshes, and a map reset (every revive) drops the map's templates from
    // its cache without taking them off: the picker keeps each one (its meshes, geometries,
    // animation data, about 2 MB) for the session. Right before ParticlesLoader.reset(), clear the
    // light picker of the materials it drops, unless a copy of the template still uses them.
    bool resolve_lights();
    void release_light_listener(avm::ScriptObject *material);
    bool dispose_method_passes(avm::ScriptObject *material, const char *pass_field);
    bool hook_removed_method_passes(const char **why);
    void release_method_passes(avm::ScriptObject *method);
    bool hook_dropped_particle_templates(const char **why);
    void release_dropped_templates(avm::ScriptObject *loader, uint32_t lifetime);
    void template_materials(avm::ScriptObject *loader3d, std::vector<avm::ScriptObject *> &out, size_t &kept);
    struct
    {
        avm::Traits *multi_pass = nullptr;        // MultiPassMaterialBase (instance traits)
        avm::Multiname *setter_mn = nullptr;      // MultiPassMaterialBase.lightPicker (setter)
        avm::Traits *single_pass = nullptr;       // SinglePassMaterialBase (instance traits), optional
        bool effects_pass = false;                // MultiPassMaterialBase._effectsPass found
        avm::Multiname *pass_setter_mn = nullptr; // MaterialPassBase.lightPicker (setter)
    } m_lights;

    // markers (rockets): heat seeking rockets (Rocket3D, BezierRocket3D, TripleBezierRocket3D) carry a marker
    // mesh on their class' static sphere geometry and static material. disposeThis() only takes it
    // off the rocket: every marker ever shown stays registered with the geometry and the material.
    // Dispose the marker right before disposeThis().
    void dispose_rocket_marker(avm::ScriptObject *rocket);

    // particles (repair robots): RepairRobotEffect3D clones the sparks particle group of the cached particle asset
    // (one clone as a template, one per robot) and cleanup() never disposes the clones: they share
    // geometries and materials with the cached asset (kept for the whole map), so every repair
    // robot ever shown stays alive with its sparks. Dispose the clones right before cleanup().
    // Engines3D (a ship's engine effects) clones the engine and speed buff particle groups of
    // global particle assets (cached for the whole session) and disposeEffects() only takes the
    // clones off the ship: their meshes stay on the shared geometries' listeners, so every speed
    // buff (and engine aura) ever shown stays alive. Optional sub-hook: dispose the clones'
    // animators and meshes right before disposeEffects(), which still takes them off the ship.
    // A one-shot 3D particle effect (Particle3D) disposes its view at its particle file's "end"
    // event; nothing else does for an EMP effect (EmpEffect3D: no auto dispose delay, not kept by
    // the effects view manager). The burning trail shockwave (fx_burning_trail_tech-shockwave.zip,
    // map 5-4: a burning trail that explodes) has no events at all, so every one stays in the map
    // view's update and render lists until the map reloads, updated and drawn every frame (~12 a
    // minute next to the trails). Optional sub-hook: before Particle3D.initAndPlay() of an EMP effect,
    // give a view whose particles have no events an auto dispose delay of 10 s (the game's own timer).
    bool resolve_particles();
    void dispose_robot_sparks(avm::ScriptObject *effect);
    bool hook_engine_effects(const char **why);
    void dispose_engine_effects(avm::ScriptObject *engines);
    bool hook_endless_emps(const char **why);
    void end_endless_emp(avm::ScriptObject *effect);

    // cannons: CannonAttackHandler plays a CannonShotEffect for every cannon shot, typed
    // PERSISTANT but only played (never added to or removed from the EffectManager). Persistent,
    // it registers on the attacker's entityDeactivated signal and EffectsViewManager3D keeps its
    // view (ChainboltEffect3D) until the map is left: every shot ever fired stays alive with the
    // attacking ship. Before EffectManager.playEffect() make it NOT_PERSISTANT, what it is: its
    // view still plays and disposes itself after 1.5 s.
    bool resolve_cannons();
    void make_cannon_shot_one_shot(avm::ScriptObject *effect);
    avm::Traits *m_cannon_shot = nullptr;           // CannonShotEffect (instance traits)

    // models: GeometryLoader and TextureLoader count the uses of every loaded model and texture in
    // a UsageGroup: a weak-keyed Dictionary whose value, the UsageCounter, keeps its key (_target),
    // so no entry ever goes. A model or texture nobody uses any more is disposed and forgotten by
    // its loader, but its counter keeps it (a model: its Loader3D, parsers, AWD blocks, meshes,
    // materials) until the map is left. Right before disposeGeometry() / disposeTexture() disposes
    // one, point its counter's target at the counter itself: the weak key goes at the next
    // collection, with the entry.
    bool resolve_models();
    void release_use_counter(avm::ScriptObject *loader, avm::ScriptObject *content);

    // meshes (pools): ObjectsPool.clearPool() (every map reset) empties all pools but only disposes the
    // IDisposable objects and particle groups: the pooled rocket meshes (clones on their class'
    // static plane and shared material) stay registered there forever, up to 48 per rocket type
    // and map change. Right before clearPool() dispose the meshes still in the pools.
    bool resolve_meshes();
    bool hook_pooled_meshes(const char **why);
    void dispose_pooled_meshes(avm::ScriptObject *pool_class);

    // meshes (debug axes): every Map and its POIZoneManager make an away3d Trident (debug axes, a
    // mesh with 4 materials and their passes) that nothing uses or disposes: 2 per map change and
    // revive. A mesh made without a material takes away3d's default material, which lists it as an
    // owner, so each Trident stays alive there. The 2D client keeps every one (~24 an hour), the 3D
    // client only the current map's. Optional: every 15 s dispose the Tridents on the default
    // material's owner list (Mesh.dispose(): material = null takes it off).
    void dispose_debug_axes();
    struct
    {
        bool resolved = false;
        avm::ScriptObject *manager = nullptr;   // DefaultMaterialManager$ (statics); nullptr: not cleaned
    } m_axes;

    // zones: TileMapPoizone3D (the tiles of a poison/radiation zone) makes its own materials
    // (subscribed to the shared light picker) and a mesh per tile, and its dispose() (every redraw
    // of the zone and map change) only takes the tiles off: the materials, with their passes, and
    // the meshes stay registered on the shared light picker and geometries. Right before its
    // dispose() dispose the tile meshes and then their materials.
    bool resolve_zones();
    void dispose_zone_tiles(avm::ScriptObject *zone);

    // renders: away3d's EntityCollector takes its render list entries from two pools that only
    // grow (EntityListItemPool, RenderableListItemPool: as many entries as the busiest frame had)
    // and freeAll() only resets their index: every entry past the last frame's keeps its entity /
    // renderable, so up to the busiest frame's count of removed and disposed 3D objects (particle
    // effects with their animators) stay alive. Before EntityCollector.clear(), every 15 s per
    // collector, clear those entries (the frame fills them again when it needs them).
    bool resolve_renders();
    void clear_stale_entries(avm::ScriptObject *collector);
    uint64_t clear_pool_entries(avm::ScriptObject *pool, uint16_t position);
    std::unordered_map<avm::ScriptObject *, uint64_t> m_render_passes;   // collector -> last pass (ms)

    // countdowns: a BindableCountDown ticks on its own setInterval until it reaches zero. The
    // assembly window's recipes get a new type and state on every update: the old temporary
    // type (AssemblyTemporaryType, days left) is dropped with its countdown still running, and
    // AssemblyTimerState.dispose() calls timer.changed.removeAll(), which also removes the
    // countdown's own handler that stops the interval at zero, so it never stops. Each running
    // interval keeps its countdown alive and fires every second. Stop() the countdown before the
    // recipe's type is replaced, before a recipe is removed and before AssemblyTimerState.dispose().
    // The same for the active boosters (PlayerBoosterItem, hours left): BoosterModel.cleanup() on
    // every connection change drops them all, the server sends them again as new items. Stop()
    // their countdowns before BoosterCategory.cleanup() empties each category's active list.
    // And a BindableSmartCountDown (server events, command center news and categories) ticks by a
    // day, an hour or a second, depending on the time left. When the step changes,
    // updateStepSize() drops its interval id without clearInterval and a new interval starts: the
    // old one keeps running for good, and keeps the countdown and its owner alive after the game
    // drops them. Before updateStepSize(), when the step is about to change, stop() the countdown.
    bool resolve_countdowns();
    void stop_countdown(avm::ScriptObject *owner, const char *field);
    bool hook_replaced_intervals(const char **why);
    void stop_replaced_interval(avm::ScriptObject *countdown);
    bool hook_removed_timer_icons(const char **why);

    // meshes (clips): Helper.movieclip2mesh() keeps one prototype mesh per resource (lasers, rockets, the
    // out of range marker: each on its class' static plane geometry, with its own material and
    // texture) and returns clones of it. Helper.clearCache() (every map change) only deletes the
    // cache entries: the prototypes stay registered on the static geometries forever, and the next
    // shot of each kind makes a new one. Right before clearCache() dispose the cached prototypes
    // (their clones keep the material until they go).
    bool hook_cached_clips(const char **why);
    void dispose_cached_clips(avm::ScriptObject *helper_class);

    // logs (gate builder): the galaxy gate builder's log (LogView) adds a line for every spin result (a
    // movie clip with its own clips, text field and tooltip) and never removes one: hundreds an
    // hour while the bot builds gates. Before a new line (unshiftOutput), past 50 lines keep the
    // newest 25 (as many as the game's own log window keeps): the old clips leave the list (their
    // tooltips go with the tooltips part), its labels cache starts over, both
    // line arrays keep the same newest entries, and the game lays out the rest right after.
    bool resolve_logs();
    bool hook_builder_log(const char **why);
    void trim_builder_log(avm::ScriptObject *log);
    bool array_atoms(avm::ScriptObject *array, std::vector<Atom> &out);
    struct
    {
        avm::ScriptObject *clip_utils = nullptr;  // MovieClipUtils (class object: statics)
        uint32_t remove_index = 0;                // vtable index of MovieClipUtils.removeDisplayObject
    } m_builder;

    // logs (Kronos text): the gate builder's Kronos view sets the htmlText of its three text fields on every
    // gate progress (each part a spin adds), also while another gate is shown and the view is
    // faded out. Each time, Flash keeps the first two wrapped lines of the Kronos info text in
    // its own memory (outside the GC heap), never freed: about 400 lines for each spin batch,
    // 2 MB a build. KronosGateProgressionView.updateTextFieldsContent() is skipped while the builder
    // shows another gate (GalaxyGateBuilderModel.displayedGateID isn't Kronos'); the Kronos view
    // fills its fields when it is shown (the model sets the gate first).
    bool hook_kronos_text(const char **why);
    bool kronos_view_hidden(avm::ScriptObject *view);

    Darkorbit &m_game;
};

#endif // LEAK_CLEANER_H
