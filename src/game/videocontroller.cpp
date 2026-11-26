#include "game/cutscenereader.h"

#include "game/animation.h"
#include "game/chunkloading.h"
#include "game/clock.h"
#include "game/colour.h"
#include "game/controllers.h"
#include "game/instanceparticles.h"
#include "game/instances.h"
#include "game/math.h"
#include "game/memory.h"
#include "game/objectnode.h"
#include "game/overlay.h"
#include "game/place.h"
#include "game/renderer.h"
#include "game/sound.h"

// The video controller around the cutscenes' playing (game/cutscenes.h): cutscenes and music-only ones queued, started and stopped
// for the scripts, the parts read handed over, its state's update, its tracks made, played a frame at a time and let go of, and the
// instances it was given for models

extern "C"
{
    // A vector's 16 bytes copied (one quadword)
    Vector4* CopyQuadword(Vector4* to, const Vector4* from) RETAIL(MovePositionFromPos2ToPos1);
}

namespace
{
// The track a queued cutscene asks for (its music plays in the context music's slot, in the movie group)
constexpr u32 QueuedTrack = 1;
// The skip hint and the disc error's title: their colours (the colour table's), size and places (the hint's further left)
constexpr ColourIndex SkipHintColour = ColourYellow;
constexpr ColourIndex DiscErrorColour = ColourMagenta;
constexpr f32 TextScale = 0.5f;
constexpr f32 SkipHintX = Rounded(0.83);
constexpr f32 DiscErrorX = Rounded(0.85);
constexpr f32 CutsceneTextY = Rounded(0.12);

// A track's place made the origin's (its w kept)
void PlaceAtOrigin(Vector4* position)
{
    f32 w = position->w;
    CopyQuadword(position, &g_DefaultBox.min);
    position->w = w;
}

const Matrix4x4* TrackSpace(VideoController* controller)
{
    return controller->bits.relative != 0 ? &controller->origin : nullptr;
}

#ifdef TT_LAB_CUTSCENES
// The context slot's player stopped before a request: a request of the track it holds only faded it back to full volume, and the
// cutscene never started
void StopContextSlot()
{
    MusicPlayer* player = g_Music->prepared[ContextMusicSlot];
    if (player == nullptr)
    {
        player = g_Music->playing[ContextMusicSlot];
    }

    if (player == nullptr)
    {
        return;
    }

    g_Music->prepared[ContextMusicSlot] = nullptr;
    g_Music->playing[ContextMusicSlot] = nullptr;
    StopMusic(player);
}

// A cutscene (or music-only one) queued, read, playing or paused is ended before another is queued: retail overwrote it, and a part
// still being read went on into the new cutscene
void EndRunning(VideoController* controller)
{
    if (controller->state >= VideoController::StateQueued && controller->state <= VideoController::StatePaused)
    {
        EndCutscene(controller);
    }
}
#endif
}

#ifdef TT_LAB_CUTSCENES
extern "C"
{
    // What TT Lab's engine has of its cutscenes (the version of what docs/DEVELOPMENT.md's "TT Lab's cutscenes" promises)
    extern const u32 g_TtLabCutscenesVersion;
    const u32 g_TtLabCutscenesVersion = 1;
}

bool CutsceneHasNoMusic(const VideoController* controller)
{
    CutsceneWord settings;
    settings.value = controller->cutsceneSettings;
    return settings.noMusic != 0;
}

bool CutsceneMusicIsKept(const VideoController* controller)
{
    CutsceneWord settings;
    settings.value = controller->cutsceneSettings;
    return settings.noMusic != 0 || settings.playsOn != 0;
}

void DropCutscene(Cutscene* cutscene)
{
    if (cutscene->reading == 0)
    {
        DestroyCutscene(cutscene, DestroyAndFree);
    }
}

void EndCutscene(VideoController* controller)
{
    u32 state = controller->state == VideoController::StatePaused ? controller->pausedState : controller->state;
    if (state == VideoController::StatePlaying && controller->bits.musicOnly == 0 && controller->cutscene != nullptr)
    {
        GiveBackInstances(controller);
    }

    StopCutscene(controller);
    controller->bits.nextPartRead = 0;
    controller->bits.firstPartRead = 0;
    controller->bits.waitingForMusic = 0;
    controller->bits.stopped = 0;
    controller->bits.skippable = 0;
    controller->bits.musicOnly = 0;
    controller->bits.musicAsked = 0;
    controller->state = VideoController::StateIdle;
    controller->pausedState = VideoController::StateIdle;
    controller->currentPart = -1;
    controller->readPart = 0;
}
#endif

u32 QueueObjectMovie(VideoController* controller, GameObject* object, InstanceContext* instance, s32 number)
{
#ifdef TT_LAB_CUTSCENES
    EndRunning(controller);
    CutsceneWord word;
    word.value = static_cast<u32>(number);
    u32 track = QueuedTrack;
    controller->cutsceneSettings = 0;
    if (word.ttLab != 0)
    {
        number = static_cast<s32>(word.number);
        track = word.track;
        controller->cutsceneSettings = word.value & CutsceneWord::Settings;
    }
#endif
    controller->object = object;
    controller->currentPart = -1;
    controller->instance = instance;
    controller->readPart = 0;
    ObjectPlace* place = instance->place;
    RotateAndTranslate(place);
    controller->origin = place->matrix;
    controller->bits.relative = 1;
    controller->chunk = instance->chunk;
    Cutscene* cutscene = ConstructCutscene(static_cast<Cutscene*>(MemoryAllocate(sizeof(Cutscene))));
    controller->cutscene = cutscene;
    LoadCutscenePart(controller, cutscene, number, static_cast<s32>(controller->readPart));
    controller->bits.firstPartRead = 0;
    controller->bits.nextPartRead = 0;
    controller->bits.waitingForMusic = 0;
    controller->bits.stopped = 0;
    controller->bits.musicOnly = 0;
    controller->state = VideoController::StateQueued;
#ifdef TT_LAB_CUTSCENES
    if (CutsceneHasNoMusic(controller))
    {
        return 1;
    }

    StopContextSlot();
#endif
    // Retail bug: the request's bits 20-31 are what the stack held, its loop bit (20) among them: the music loops or not by
    // chance (here it doesn't)
    MusicRequest request;
    request.bits.value = 0;
#ifdef TT_LAB_CUTSCENES
    request.bits.track = track;
    request.bits.loops = word.ttLab != 0 ? word.loops : 0;
#else
    request.bits.track = QueuedTrack;
#endif
    request.bits.group = MovieGroup;
    request.left = 1.0f;
    request.right = 1.0f;
    request.fadeTime = 0.0f;
#ifdef TT_LAB_CUTSCENES
    // No player took it: the cutscene starts silent (it waited for music that never came)
    if (PlayMusicRequest(ContextMusicSlot, &request) == 0)
    {
        word.value = controller->cutsceneSettings;
        word.noMusic = 1;
        controller->cutsceneSettings = word.value;
    }
#else
    PlayMusicRequest(ContextMusicSlot, &request);
#endif
    return 1;
}

u32 QueueMovie(VideoController* controller, s32 track, TimeClock* clock, u32 loops)
{
#ifdef TT_LAB_CUTSCENES
    EndRunning(controller);
    controller->cutsceneSettings = 0;
#endif
    // The request's bits 21-31 are what the stack held in retail (the music doesn't read them)
    MusicRequest request;
    request.bits.value = 0;
    request.bits.track = static_cast<u32>(track);
    request.bits.group = MovieGroup;
    request.bits.loops = loops;
    request.left = 1.0f;
    request.right = 1.0f;
    request.fadeTime = 0.0f;
    u32 asked = static_cast<u32>(PlayMusicRequest(ContextMusicSlot, &request)) & 1;
    controller->bits.musicAsked = asked != 0;
    if (asked != 0)
    {
        controller->bits.musicOnly = 1;
        controller->bits.waitingForMusic = 0;
        controller->state = VideoController::StateQueued;
        controller->clock = clock;
    }

    return asked;
}

u32 VideoReady(VideoController* controller)
{
    if (controller->bits.musicOnly == 0)
    {
        return 0;
    }

    return MusicSlotPrepared(ContextMusicSlot);
}

u32 StartQueuedMovie(VideoController* controller, TimeClock* clock)
{
    if (controller->bits.musicAsked == 0)
    {
        return 0;
    }

    if (MusicSlotPrepared(ContextMusicSlot) == 0)
    {
        controller->bits.waitingForMusic = 1;
        controller->waitedFrames++;
        return 0;
    }

    controller->clock = clock;
    controller->bits.waitingForMusic = 0;
    controller->startTime = clock->time;
    controller->frameShare = 0.0f;
    controller->partFrame = 0;
    controller->frame = 0;
    controller->part = 0;
    controller->now = clock->time;
    PlayPreparedMusic(1.0f, 1.0f, 0.0f, ContextMusicSlot);
    controller->bits.musicAsked = 0;
    controller->state = VideoController::StatePlaying;
    return 1;
}

u32 CutsceneSeen(VideoController* controller)
{
    auto* node = static_cast<ObjectNodeBase*>(GetGameNode(&controller->instance->nodes, NodeObject));
    ChunkEntry* chunk = ChunkOfIndex(g_ChunkManager, node->agent->chunkIndex);
    return GetPersistentFlag(chunk->savedFlags, node->agent->id);
}

void StopScriptMovie(VideoController* controller)
{
#ifdef TT_LAB_CUTSCENES
    // A cutscene queued, read, playing or paused ends at once (retail played a single part on to its end, and a multi-part one's next
    // part threw the playing part away with its characters still taken); music only, or nothing running, as retail
    if (controller->bits.musicOnly == 0 && controller->state >= VideoController::StateQueued &&
        controller->state <= VideoController::StatePaused)
    {
        EndCutscene(controller);
        return;
    }
#endif
    controller->bits.stopped = 1;
    if (controller->state == VideoController::StateReady)
    {
        if (controller->cutscene != nullptr)
        {
            DestroyCutscene(controller->cutscene, DestroyAndFree);
            controller->cutscene = nullptr;
        }

        if (controller->nextPart != nullptr)
        {
            DestroyCutscene(controller->nextPart, DestroyAndFree);
            controller->nextPart = nullptr;
        }

        controller->state = VideoController::StateIdle;
    }

    StopCutsceneMusic(controller);
    controller->waitedFrames = 0;
}

void CutscenePartRead(VideoController* controller, Cutscene* cutscene)
{
#ifdef TT_LAB_CUTSCENES
    // The reader only hands over the parts the controller has (game/cutscenereader.cpp). Paused, the first part makes the state it
    // resumes in Ready (retail made it Ready, and resuming put Queued back), and Ready tries a waiting start every frame
    if (cutscene == controller->cutscene)
    {
        controller->bits.firstPartRead = 1;
        controller->waitedFrames = 0;
        if (controller->state == VideoController::StatePaused)
        {
            controller->pausedState = VideoController::StateReady;
            return;
        }

        controller->state = VideoController::StateReady;
        UpdateReadyCutscene(controller);
        return;
    }

    if (cutscene == controller->nextPart)
    {
        controller->waitedFrames = 0;
        controller->bits.nextPartRead = 1;
    }
#else
    u32 state = controller->state;
    if (state == VideoController::StateIdle || state == VideoController::StateFinished ||
        controller->bits.stopped != 0)
    {
        if (controller->cutscene != nullptr)
        {
            DestroyCutscene(controller->cutscene, DestroyAndFree);
            controller->cutscene = nullptr;
        }

        Cutscene* next = controller->nextPart;
        if (next != nullptr && cutscene == next && controller->state == VideoController::StateQueued)
        {
            DestroyCutscene(cutscene, DestroyAndFree);
            controller->nextPart = nullptr;
        }

        controller->waitedFrames = 0;
        controller->state = VideoController::StateIdle;
        return;
    }

    if (cutscene == controller->cutscene)
    {
        controller->bits.firstPartRead = 1;
        controller->state = VideoController::StateReady;
        if (controller->bits.waitingForMusic != 0)
        {
            StartReadCutscene(controller, GetContextClock(controller->instance));
        }

        controller->waitedFrames = 0;
        return;
    }

    if (cutscene == controller->nextPart)
    {
        controller->waitedFrames = 0;
        controller->bits.nextPartRead = 1;
    }
#endif
}

#ifdef TT_LAB_CUTSCENES
void StopCutsceneMusic(VideoController* controller)
{
    if (!CutsceneMusicIsKept(controller))
    {
        FadeOutMusicSlot(0.0f, ContextMusicSlot);
    }
}
#else
void StopCutsceneMusic(VideoController*)
{
    FadeOutMusicSlot(0.0f, ContextMusicSlot);
}
#endif

InstanceContext* ModelInstance(VideoController* controller, u16 model)
{
    for (u32 index = 0; index < controller->modelCount; index++)
    {
        if (controller->models[index] == model)
        {
            return controller->modelInstances[index];
        }
    }

    return nullptr;
}

void SetVideoModelInstance(VideoController* controller, u32 model, InstanceContext* instance)
{
    u16 id = static_cast<u16>(model);
    bool found = false;
    for (u32 index = 0; index < controller->modelCount; index++)
    {
        if (controller->models[index] == id)
        {
            controller->modelInstances[index] = instance;
            found = true;
        }
    }

    if (!found && controller->modelCount < VideoController::ModelCount)
    {
        controller->models[controller->modelCount] = id;
        controller->modelInstances[controller->modelCount] = instance;
        controller->modelCount++;
    }
}

void GiveBackInstances(VideoController* controller)
{
    for (u32 index = 0; index < controller->cutscene->instanceTrackCount; index++)
    {
        PlayedInstanceTrack* track = &controller->instanceTracks[index];
        if (track->bits.given != 0)
        {
            GiveBackInstance(controller, track->instance);
        }
    }
}

void GiveBackInstance(VideoController*, InstanceContext* instance)
{
    Agent* agent = static_cast<ObjectNodeBase*>(GetGameNode(&instance->nodes, NodeObject))->agent;
    CallVirtual<void>(agent, agent->vtable, Agent::UnfreezeSlot);
    auto* model = static_cast<ModelNode*>(GetGameNode(&instance->nodes, NodeModel));
    if (model->animator != nullptr)
    {
        StopOgiAnimation(model->animator, 0, OgiAnimator::RootJoint);
    }
}

void DrawSkipHint(VideoController* controller)
{
    Renderer* renderer = G_Renderer_;
    renderer->textScale.y = TextScale;
    renderer->textScale.x = TextScale;
    u32 colour;
    GetColor(&colour, SkipHintColour);
    renderer->colour = colour;
    QueueText(renderer, controller->skipHint.string, SkipHintX, CutsceneTextY);
}

void DrawDiscError(VideoController* controller)
{
    Renderer* renderer = G_Renderer_;
    renderer->textScale.y = TextScale;
    renderer->textScale.x = TextScale;
    u32 colour;
    GetColor(&colour, DiscErrorColour);
    renderer->colour = colour;
    QueueText(renderer, controller->discErrorTitle.string, DiscErrorX, CutsceneTextY);
}

void VideoController::Pause()
{
    pausedState = state;
    state = StatePaused;
}

void VideoController::Resume()
{
    state = pausedState;
}

void VideoController::Update()
{
    switch (state)
    {
    case StateIdle:
        UpdateIdleCutscene(this);
        break;
    case StateQueued:
        UpdateQueuedCutscene(this);
        break;
    case StateReady:
        UpdateReadyCutscene(this);
        break;
    case StatePlaying:
        UpdatePlayingCutscene(this);
        break;
    case StatePaused:
        UpdatePausedCutscene(this);
        break;
    case StateFinished:
        UpdateFinishedCutscene(this);
        break;
    }
}

void VideoController::Reset()
{
    StopCutscene(this);
    bits.musicOnly = 0;
    state = StateIdle;
    currentPart = -1;
    pausedState = StateIdle;
    readPart = 0;
}

void UpdateIdleCutscene(VideoController*)
{
}

#ifdef TT_LAB_CUTSCENES
// A start waiting is tried every frame (retail tried it once, when the part was read, and a cutscene whose music wasn't prepared by
// then never started)
void UpdateReadyCutscene(VideoController* controller)
{
    if (controller->bits.waitingForMusic != 0)
    {
        StartReadCutscene(controller, GetContextClock(controller->instance));
    }
}
#else
void UpdateReadyCutscene(VideoController*)
{
}
#endif

void UpdatePausedCutscene(VideoController* controller)
{
    TimeClock* clock = controller->clock;
    if (clock != nullptr && clock->flags.running == 0)
    {
        controller->state = controller->pausedState;
    }
}

void UpdateFinishedCutscene(VideoController*)
{
}

void PlayInstanceTracks(VideoController* controller)
{
    if (controller->cutscene == nullptr)
    {
        return;
    }

    for (u32 index = 0; index < controller->cutscene->instanceTrackCount; index++)
    {
        PlayInstanceTrackFrame(controller->frameShare, &controller->instanceTracks[index], &controller->cutscene->instanceTracks[index],
                               controller->partFrame, TrackSpace(controller));
    }
}

void PlayEmitterTracks(VideoController* controller)
{
    if (controller->cutscene == nullptr)
    {
        return;
    }

    for (u32 index = 0; index < controller->cutscene->emitterTrackCount; index++)
    {
        PlayEmitterTrackFrame(controller->frameShare, &controller->emitterTracks[index], &controller->cutscene->emitterTracks[index],
                              controller->partFrame, TrackSpace(controller));
    }
}

void PlaySoundTracks(VideoController* controller)
{
    if (controller->cutscene == nullptr)
    {
        return;
    }

    for (u32 index = 0; index < controller->cutscene->soundTrackCount; index++)
    {
        PlaySoundTrackFrame(controller->frameShare, &controller->soundTracks[index], &controller->cutscene->soundTracks[index],
                            controller->partFrame, TrackSpace(controller));
    }
}

void PlayCameraTrack(VideoController* controller)
{
    PlayCameraTrackFrame(controller->frameShare, &controller->cameraTrack, &controller->cutscene->camera, controller->partFrame,
                         TrackSpace(controller));
}

void ConstructCameraTrack(PlayedCameraTrack* track)
{
    track->cutting = false;
    track->track = nullptr;
    track->values = nullptr;
    track->cuts = nullptr;
    track->shot = 0;
}

void NextShot(PlayedCameraTrack* track)
{
    if (track->values != nullptr)
    {
        MemoryDeallocate2_(track->values);
    }

    track->values = nullptr;
    track->shot++;
}

PlayedInstanceTrack* ConstructInstanceTrack(PlayedInstanceTrack* track)
{
    ResetInstanceTrack(track);
    return track;
}

void ResetInstanceTrack(PlayedInstanceTrack* track)
{
    track->track = nullptr;
    track->bits.given = 0;
    track->values = nullptr;
    track->instance = nullptr;
    track->animation = nullptr;
    track->rotation.z = 0.0f;
    track->rotation.y = 0.0f;
    track->rotation.x = 0.0f;
    track->rotation.w = 1.0f;
    PlaceAtOrigin(&track->position);
}

// Retail bug: the data of its values (made by its frames) isn't freed: every cutscene loses 0x14 bytes per instance track
void ReleaseInstanceTrack(PlayedInstanceTrack* track)
{
    if (track->animation != nullptr)
    {
        DestroyAnimation(track->animation, DestroyAndFree);
    }

    InstanceContext* instance = track->instance;
    if (instance != nullptr && track->bits.given == 0)
    {
        CallVirtual<u32>(instance, instance->vtable, InstanceContext::ReleaseSlot);
    }

    ResetInstanceTrack(track);
}

void SetTrackInstance(PlayedInstanceTrack* track, InstanceContext* instance, u32 given)
{
    track->instance = instance;
    track->bits.given = given;
}

PlayedEmitterTrack* ConstructEmitterTrack(PlayedEmitterTrack* track)
{
    track->emitter = NoEmitter;
    track->track = nullptr;
    track->values = nullptr;
    for (s32& angle : track->angles)
    {
        angle = 0;
    }

    PlaceAtOrigin(&track->position);
    return track;
}

void ReleaseEmitterTrack(PlayedEmitterTrack* track)
{
    if (track->emitter != NoEmitter)
    {
        StopEmitter(track->emitter);
    }

    track->emitter = NoEmitter;
}

PlayedSoundTrack* ConstructSoundTrack(PlayedSoundTrack* track)
{
    ResetSoundTrack(track);
    return track;
}

void ResetSoundTrack(PlayedSoundTrack* track)
{
    track->track = nullptr;
    track->unused00 = -1;
    track->values = nullptr;
    PlaceAtOrigin(&track->position);
    track->volume = -1.0f;
}

void ReleaseSoundTrack(PlayedSoundTrack*)
{
}
