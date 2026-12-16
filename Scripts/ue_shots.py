# -*- coding: utf-8 -*-
"""What the plugin's shot scripts (Scripts/NightCity/*Shots.py, Scripts/CS2Road/*Shots.py) share: one SceneCapture2D and its render
target; the views taken one after another on the editor's post-tick, each captured every tick until it has had its warm-up frames (and
seconds) and then written as <name>.png; the modules a facade draws per slot; the sun and sky turned for the shots; the city field's map
shown over them; a road network built in one go.

A script in one of those folders puts this folder on sys.path and imports it:

  sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
  import ue_shots

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing here saves anything.
"""
import json
import os

import unreal

ALWAYS = unreal.PropertyAccessChangeNotifyMode.ALWAYS

# The facade's slots in the order ACSCityBuildingActor::Facade holds its components (one per slot, null where the kit has none;
# ACSCityStreetActor::Facade the same for each of its kits in turn), as the C++ that numbers them names them
# (UCSCityFacadeKit::GetFacadeSlotNames, held to CSCityFacade.h's enums at compile time): asked of the editor, so that no copy here can
# fall out of step with them. Needs an editor built with that function.
FACADE_SLOTS = tuple(str(name) for name in unreal.CSCityFacadeKit.get_facade_slot_names())


def make_capture(width=1600, height=900, fov=None):
    """A SceneCapture2D at the origin drawing the final colour into a width x height RGBA8 render target, only when asked
    (capture_scene); fov, when given, its horizontal field of view in degrees. Returns the actor, its component and the target."""
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    rt = unreal.RenderingLibrary.create_render_target2d(world, width, height, unreal.TextureRenderTargetFormat.RTF_RGBA8, unreal.LinearColor(0, 0, 0, 1), False)
    capture = actors.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 0))
    comp = capture.get_component_by_class(unreal.SceneCaptureComponent2D)
    comp.set_editor_property("texture_target", rt)
    comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_FINAL_COLOR_LDR)
    if fov is not None:
        comp.set_editor_property("fov_angle", fov)
    comp.set_editor_property("capture_every_frame", False)
    comp.set_editor_property("capture_on_movement", False)
    # Without a view state the level's post-process exposure does not apply and Lumen never runs.
    comp.set_editor_property("always_persist_rendering_state", True)
    return capture, comp, rt


def aim(capture, location, look):
    """The capture moved to location, looking at look: a point, or a rotation as it is."""
    rotation = look if isinstance(look, unreal.Rotator) else unreal.MathLibrary.find_look_at_rotation(location, look)
    capture.set_actor_location_and_rotation(location, rotation, False, True)


def drawn_modules(actor):
    """The modules actor's facade draws in each slot of FACADE_SLOTS (its own kit's, for a street), read back from the GPU (blocking,
    one read a component): {slot: count} for the slots that have a component."""
    counts = {}
    for slot, component in zip(FACADE_SLOTS, actor.get_editor_property("facade")):
        if component:
            counts[slot] = component.debug_read_drawn_instance_count_sync()
    return counts


def rebuild_buildings(buildings):
    """Each building built again, as the editor's property change does (Rebuild is not exposed to Python)."""
    for building in buildings:
        building.set_editor_property("height", building.get_editor_property("height"), notify_mode=ALWAYS)


def build_network(network):
    """A road network built now, all of it in one go: a background editor does not tick it, the ground waits for the buildings, and
    whatever video memory another editor holds does not hold it back."""
    network.set_editor_property("min_free_video_memory", 0)
    network.set_editor_property("max_tiles_per_batch", 0)
    network.rebuild()


def turn_sun(pitch, yaw, sky):
    """The level's sun turned to pitch and yaw (degrees, roll 0) and its sky light's intensity set to sky, so that the faces the cameras
    see are lit and the shaded sides can be read. Nothing is saved."""
    for actor in unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors():
        if isinstance(actor, unreal.DirectionalLight):
            actor.set_actor_rotation(unreal.Rotator(roll=0.0, pitch=pitch, yaw=yaw), False)
        if isinstance(actor, unreal.SkyLight):
            actor.get_component_by_class(unreal.SkyLightComponent).set_intensity(sky)


def show_field_map(fields, channel):
    """The city fields' map of channel (a CSCityFieldChannel name) over the shots: a capture draws as a game view, so hidden-in-game has
    to go too."""
    for field in fields:
        field_map = field.get_editor_property("map")
        field_map.set_editor_property("always_show", True)
        field.set_editor_property("brush_channel", getattr(unreal.CSCityFieldChannel, channel), notify_mode=ALWAYS)
        field_map.set_hidden_in_game(False)
        # Its proxy made again, with the channel and the flag it was given.
        field_map.set_visibility(False)
        field_map.set_visibility(True)


def write_json(out_dir, data, name="summary.json"):
    """data written to out_dir/name, indented, the text as it is (not escaped to ASCII)."""
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, name), "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2, ensure_ascii=False)


class Shots:
    """Views taken one after another from one capture (make_capture) on the editor's post-tick; the editor quits after the last.

    A view is (name, location, look[, fov, ...]): look a point to look at or a rotation (aim); fov the horizontal field of view in degrees,
    left out or None for the capture's own (fov here). Items past the fourth are the script's own. A view is captured every tick until it
    has had warmup frames and its seconds (eye adaptation and Lumen settle in time, not in frames), then written to out_dir/<name>.png and
    its name added to done.

    settle_ticks  the ticks before the first view: streaming, the proxies, the facade writes and the first Lumen frames.
    ready         when given, asked every ready_every ticks after those until it says True; the first view starts then and is first
                  captured the tick after.
    on_begin      called with a view as it starts, before the capture moves there; what it returns, when not None, is the seconds that
                  view waits instead of seconds.
    on_finish     called after the last view, or at once when there are none; False from it logs FAILED in place of done.
    A tick that raises logs it and quits the editor: a callback that raises every tick would never quit it.
    """

    def __init__(self, tag, out_dir, views, width=1600, height=900, fov=None, warmup=48, seconds=0.0, settle_ticks=60, ready=None,
                 ready_every=1, on_begin=None, on_finish=None):
        self.tag = tag
        self.out_dir = out_dir
        self.views = views
        self.warmup = warmup
        self.seconds = seconds
        self.settle_ticks = settle_ticks
        self.ready = ready
        self.ready_every = ready_every
        self.on_begin = on_begin
        self.on_finish = on_finish
        self.world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
        self.capture, self.comp, self.rt = make_capture(width, height, fov)
        self.done = []
        self.ticks = 0
        self.index = -1
        self.frames = 0
        self.elapsed = 0.0
        self.wait = seconds
        self.handle = None

    def start(self):
        os.makedirs(self.out_dir, exist_ok=True)
        self.handle = unreal.register_slate_post_tick_callback(self._tick)

    def _tick(self, delta):
        try:
            self._step(delta)
        except Exception as error:
            unreal.log_error("{} failed: {}".format(self.tag, error))
            unreal.unregister_slate_post_tick_callback(self.handle)
            unreal.SystemLibrary.quit_editor()

    def _step(self, delta):
        self.ticks += 1
        if self.ticks < self.settle_ticks:
            return
        if self.index < 0:
            if not self.views:
                self._finish()
                return
            if self.ready:
                if self.ticks % self.ready_every or not self.ready():
                    return
                self._begin(0)
                return
            self._begin(0)
        self.comp.capture_scene()
        self.frames += 1
        self.elapsed += delta
        if self.frames < self.warmup or self.elapsed < self.wait:
            return
        name = self.views[self.index][0]
        unreal.RenderingLibrary.export_render_target(self.world, self.rt, self.out_dir, name + ".png")
        self.done.append(name)
        unreal.log("{} shot {}".format(self.tag, name))
        if self.index + 1 < len(self.views):
            self._begin(self.index + 1)
        else:
            self._finish()

    def _begin(self, index):
        view = self.views[index]
        self.wait = self.seconds
        if self.on_begin:
            wait = self.on_begin(view)
            if wait is not None:
                self.wait = wait
        fov = view[3] if len(view) > 3 else None
        if fov is not None:
            self.comp.set_editor_property("fov_angle", fov)
        aim(self.capture, view[1], view[2])
        self.index = index
        self.frames = 0
        self.elapsed = 0.0

    def _finish(self):
        unreal.unregister_slate_post_tick_callback(self.handle)
        passed = self.on_finish() if self.on_finish else None
        unreal.get_editor_subsystem(unreal.EditorActorSubsystem).destroy_actor(self.capture)
        if passed is False:
            unreal.log_error("{} FAILED".format(self.tag))
        else:
            unreal.log("{} done".format(self.tag))
        unreal.SystemLibrary.quit_editor()
