#pragma once
// Smooth characters ([vr] smooth_characters, with the smooth camera): each
// picture of the smooth camera has a character part of the way between where it
// was an update ago and where it is now.
//
// The game updates its enemies and NPCs 30 times a second. To show one part of
// the way between two updates, three things have to be known while it draws:
// which object is drawing, where it stood an update ago, and what each piece of
// it looked like then.
//
// Which object: the game calls every object's draw through entry +0x08 of its
// class table and nowhere directly, so the entries of the listed classes
// (psobbvr_smoothclasses.hpp) are pointed at a wrapper that notes the object
// around the game's own method.
//
// What it looked like: the game poses a model on the CPU, relative to the
// model's root, and hands it over strip by strip. The device sees the model tree
// begin, its root's matrix and every strip (OnWorldTransform, OnStrip), and the
// return address into the game says which of these a call is. The model tree and
// the strip's place in the model file are read from the caller's arguments on
// the stack. They are what a piece is recognised by: "the n-th strip" is not
// enough, because the game leaves strips out as an enemy loses parts or fades.
//
// Two moments are kept for each object, the picture being drawn and the one
// presented before it, and change places when a picture is presented, as the
// camera's do (psobbvr_smoothcam.hpp).
//
// How it is moved: by the view its draws are seen through, one for each picture
// and eye (ClaimDraw, stereo::ObjectView). The game's matrices, vertices and
// memory stay as they are, and there are no more draws than before. Place
// and facing are the object's own fields. Whatever is drawn inside its draw with
// a matrix of its own (a model tree's root, a flat shadow) is a part: its matrix
// against the object's frame is taken part of the way as well, so that a height,
// a lunge or a shadow on the ground moves as it should and not just along with
// the object. The detailed shadow is drawn from the update's own place.
//
// What comes off an enemy (a missile, a thrown arm, the pieces of one that bursts)
// is drawn by an object of its own, most of which keep their places elsewhere or
// keep several. Those have the world for their frame: every root is then in the
// world and goes its own way (LOOSE, SWARM). So do the objects that draw a boss
// while a scene runs.
//
// The limbs (setting 2): the vertices are posed against the root, so with the
// root on its way a strip only needs each vertex part of the way between its two
// places there. Each picture's draw of the strip is handed a copy like that
// instead of the game's vertices (Vertices). Decided for the object and the tree,
// so that a body is not half one way and half the other.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#include <windows.h>
#include <d3d9.h>

#include "psobbvr_gamecam.hpp"
#include "psobbvr_log.hpp"
#include "psobbvr_smoothclasses.hpp"
#include "psobbvr_vr.hpp"

namespace smoothbodies {

// ---- What is read from the game ---------------------------------------------

// Class table entry the draw walks call: thiscall, no stack arguments, result
// unused (call sites 0x00818F69, 0x0081796D, 0x008179A8, 0x008179E3, 0x00817A94,
// and 0x00787A25 for the shadow map).
constexpr uintptr_t DRAW_ENTRY = 0x08;

// Object fields: flags (word; the shadow walk 0x007879E0 sets this bit around
// the draw) and the entity's id (word; the look-up by id 0x007B4D18 compares it).
constexpr uintptr_t OBJECT_FLAGS_OFFSET = 0x08;
constexpr uint16_t OBJECT_IN_SHADOW_WALK = 0x400;
constexpr uintptr_t OBJECT_ID_OFFSET = 0x1C;

// Which walk over the objects is running: +0x1C of the root object 0x00ACA2E4.
// 0x00817604 and 0x00818FA8 set bit 2 for the scene, 0x00817D74 bit 8 for the
// shadow walk, which the floor's reflection (0x00818A68, bit 0x20) and the scene
// drawn into a texture (0x00818940, bit 0x10) run inside of.
constexpr uintptr_t WALK_STATE_ADDR = 0x00ACA300;
constexpr uint32_t WALK_SCENE = 0x02;
constexpr uint32_t WALK_SHADOW = 0x08;
constexpr uint32_t WALK_LATE = 0x200;  // the pass for see-through characters, 0x00817934

// Return addresses of the game's SetTransform(WORLD) calls.
// 0x0082F5BC, called only by 0x0082E344 (returning to TREE_START_CALLER), which
// begins every draw of a model tree.
constexpr uintptr_t TREE_START_SITE = 0x0082F5D4;
constexpr uintptr_t TREE_START_CALLER = 0x0082E349;
// 0x00844AD0, before each bone's mesh: the matrix of the tree's root in the
// world, the same for all its bones. The flat shadow's drawer calls it as well,
// with the last tree's.
constexpr uintptr_t ROOT_MATRIX_SITE = 0x00844AFD;
// 0x00844B38: quads with a matrix of their own. The flat round shadow is four of
// them, drawn inside the character's own draw (0x0052D46C, mostly by way of
// 0x00779D4C); with detailed shadows on, only where the caller insists, as a
// Monest's does. Each quad's DrawPrimitiveUP returns to FLAT_QUAD_DRAW, and the
// identity is set again after it (0x00844B54, from 0x00ACD460).
constexpr uintptr_t FLAT_QUAD_SITE = 0x00844B50;
constexpr uintptr_t FLAT_QUAD_DRAW = 0x0082C06E;
constexpr uintptr_t QUAD_RESET_SITE = 0x00844B6C;
// 0x0082F1D0: a stiff model (weapons, mags).
constexpr uintptr_t STIFF_MODEL_SITE = 0x0082F1FF;

// Where the callers of 0x0082E344 were called from has the tree as their first
// argument. Counted in 4-byte words from SetTransform's return address: its three
// arguments (1 to 3), the return addresses into 0x0082E344 (4) and into the caller
// (5), what the caller has pushed, its own return address, the tree.
constexpr size_t TREE_START_CALLER_WORD = 4;
constexpr size_t TREE_CALLER_WORD = 5;
struct TreeCaller {
    uintptr_t ret;
    size_t tree_word;
};
constexpr TreeCaller TREE_CALLERS[] = {
    {0x00830471, 7},  // 0x0083046C: posed from one clip
    {0x008304E5, 7},  // 0x008304E0: one clip, and the meshes' shapes from another (slimes)
    {0x008302C9, 7},  // 0x008302C4: from two clips mixed
    {0x00830A2D, 7},  // 0x00830A28: one clip, solid and see-through strips apart
    {0x008309DD, 7},  // 0x008309D8: two clips, the same
    {0x0082E1F3, 9},  // 0x0082E1E8: not posed; pushes esi and ebx first
};
// 0x0082E6B0 draws one mesh by itself (the pieces of a burst enemy): no tree, so it
// is a part, by the root's matrix.
constexpr uintptr_t MESH_START_CALLER = 0x0082E6B6;
constexpr size_t MESH_WORD = 8;  // its argument, counted as above; it pushes esi first

// A bone of a model tree, as the walks 0x00847324 and 0x0082E1E8 read it.
constexpr uintptr_t BONE_SIZE = 0x34;
constexpr uintptr_t BONE_FLAGS_OFFSET = 0x00;
constexpr uintptr_t BONE_MESH_OFFSET = 0x04;
constexpr uintptr_t BONE_CHILD_OFFSET = 0x2C;
constexpr uintptr_t BONE_NEXT_OFFSET = 0x30;
constexpr uint32_t BONE_HIDDEN = 0x08;       // its mesh is not drawn
constexpr uint32_t BONE_NO_CHILDREN = 0x10;  // the walk that does not pose skips what is below
// Which strips of a mesh 0x0082E818 draws (bit 1 solid, bit 2 see-through); all
// of them while bit 1 of the drawing flags is set, which 0x0083DCF8 looks at after
// the tree's first SetTransform. And whether 0x0082E6C8 takes its other mesh
// routine.
constexpr uintptr_t MESH_HALVES_ADDR = 0x00AD9804;
constexpr uint32_t ALL_HALVES = 3;
constexpr uintptr_t DRAW_FLAGS_ADDR = 0x00AF034C;
constexpr uint32_t DRAW_ALL_HALVES = 0x01;
constexpr uintptr_t OTHER_MESH_ROUTINE_ADDR = 0x00ACBF1C;

// The strip routines (tables 0x00A22D20 to 0x00A23020; the two callers are
// 0x008370E4 and 0x00836F90), by the return address of their one DrawPrimitiveUP.
// Their argument is the chunk of the model file they draw, `chunk_word` 4-byte words
// above that return address. A chunk begins with its type (byte) and has the
// number of its strips in the low 14 bits of the word at +4.
constexpr uint8_t CHUNK_PLAIN = 0x40;       // no texture coordinates
constexpr uint8_t CHUNK_TEXTURED = 0x41;
constexpr uint8_t CHUNK_TEXTURED_2 = 0x42;  // finer texture coordinates
struct StripSite {
    uintptr_t ret;
    size_t chunk_word;
    uint8_t type;
};
constexpr StripSite STRIP_SITES[] = {
    {0x00847DE9, 14, CHUNK_PLAIN}, {0x00847F9B, 18, CHUNK_TEXTURED}, {0x0084814F, 18, CHUNK_TEXTURED_2},
    {0x0084824F, 15, CHUNK_PLAIN}, {0x008483C4, 18, CHUNK_TEXTURED}, {0x0084853C, 18, CHUNK_TEXTURED_2},
    {0x0084867E, 14, CHUNK_PLAIN}, {0x00848832, 18, CHUNK_TEXTURED}, {0x008489E6, 18, CHUNK_TEXTURED_2},
    {0x00848AE7, 14, CHUNK_PLAIN}, {0x00848C5B, 18, CHUNK_TEXTURED}, {0x00848DCF, 18, CHUNK_TEXTURED_2},
    {0x00848F0D, 14, CHUNK_PLAIN}, {0x008490BF, 18, CHUNK_TEXTURED}, {0x00849273, 18, CHUNK_TEXTURED_2},
    {0x00849373, 15, CHUNK_PLAIN}, {0x008494E8, 18, CHUNK_TEXTURED}, {0x00849660, 18, CHUNK_TEXTURED_2},
    {0x008497A1, 14, CHUNK_PLAIN}, {0x00849953, 18, CHUNK_TEXTURED}, {0x00849B07, 18, CHUNK_TEXTURED_2},
    {0x00849C07, 15, CHUNK_PLAIN}, {0x00849D7C, 18, CHUNK_TEXTURED}, {0x00849EF4, 18, CHUNK_TEXTURED_2},
    {0x00849FE2, 14, CHUNK_PLAIN}, {0x0084A142, 18, CHUNK_TEXTURED}, {0x0084A2A2, 18, CHUNK_TEXTURED_2},
};

// ---- Pointers from the game's stack and model files ---------------------------

// Memory known to be readable, asked for once a picture: thousands of reads of
// the same few heap blocks, and the question is a system call.
struct Range {
    uintptr_t begin = 0, end = 0;
    bool Has(uintptr_t at, size_t size) const { return at >= begin && at < end && size <= end - at; }
};
constexpr int RANGES = 64;
inline Range ranges[RANGES];
inline int range_count = 0, range_last = 0;

inline bool AskReadable(uintptr_t at, size_t size) {
    MEMORY_BASIC_INFORMATION info;
    if (at < 0x10000 || !diag::Accessible(at, size, false) ||
        VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0)
        return false;
    Range found;
    found.begin = reinterpret_cast<uintptr_t>(info.BaseAddress);
    found.end = found.begin + info.RegionSize;
    // The answer starts at the page asked about; from the block's own beginning
    // it covers what lies before that too.
    if (VirtualQuery(info.AllocationBase, &info, sizeof(info)) != 0) {
        const uintptr_t begin = reinterpret_cast<uintptr_t>(info.BaseAddress);
        if (begin < found.begin && begin + info.RegionSize == found.end)
            found.begin = begin;
    }
    range_last = range_count < RANGES ? range_count++ : (range_last + 1) % RANGES;
    ranges[range_last] = found;
    return true;
}
inline bool Readable(uintptr_t at, size_t size) {
    if (ranges[range_last].Has(at, size))
        return true;
    for (int i = 0; i < range_count; i++)
        if (ranges[i].Has(at, size)) {
            range_last = i;
            return true;
        }
    return AskReadable(at, size);
}

template <typename T>
inline T Read(uintptr_t at) {
    return *reinterpret_cast<const T*>(at);
}

// ---- The records --------------------------------------------------------------

struct Pose {
    float at[3] = {};
    int32_t facing = 0;  // 65536 = a full turn
};

// The object's own frame: a turn by its facing, then its place. The turn is the
// one of the game's matrix helper 0x0082D8BC, which like this looks at the lower
// 16 bits of an angle only.
inline D3DMATRIX FrameOf(const float at[3], float facing) {
    const float a = facing * (6.2831853f / 65536.0f);
    D3DMATRIX m = vrmod::Identity();
    m._11 = m._33 = cosf(a);
    m._31 = sinf(a);
    m._13 = -m._31;
    m._41 = at[0];
    m._42 = at[1];
    m._43 = at[2];
    return m;
}
inline D3DMATRIX FrameOf(const Pose& pose) {
    return FrameOf(pose.at, (float)(int16_t)pose.facing);
}

struct Strip {
    uintptr_t chunk;
    int nth;       // of the strips drawn from that chunk in this tree
    int partner;   // the same strip in the moment before (Moment::strips), or -1
    D3DPRIMITIVETYPE type;
    UINT vertices, stride;
    DWORD fvf;
    int floats;    // kept of each vertex: position, and the normal where there is one
    size_t first;  // of them, in Moment::points
    bool SameKind(const Strip& s) const {
        return type == s.type && vertices == s.vertices && stride == s.stride && fvf == s.fvf;
    }
};

// How a strip's vertices are drawn: on their way, or why as they are now.
enum LimbsAs : int {
    LIMBS_BLENDED,
    LIMBS_LEVEL,     // the setting has the body alone, or the class is a SWARM
    LIMBS_NO_GLIDE,  // the object is drawn where it is now
    LIMBS_FAR,
    LIMBS_TREE,      // the tree has no partner, or that one draws other pieces
    LIMBS_STRIP,     // the strip has no partner of its kind
    LIMBS_KINDS
};

struct Tree {
    uintptr_t tree;
    int nth;               // of the times this tree began in this moment
    int partner;           // the same tree in the moment before (Moment::trees), or -1
    bool readable;         // the walk over its bones came to an end
    bool same_shape;       // it has a partner, and that one draws the same pieces
    LimbsAs limbs;         // for all of its strips, decided before the first
    bool root_known;
    bool taken;            // is the partner of one in the moment after (Nearest)
    uint64_t fingerprint;  // which bones, meshes and hidden bones it consists of
    D3DMATRIX root;        // against the object's own frame
    size_t first_strip, strips;
};

// What was drawn with a matrix that is no known tree's root.
struct Part {
    uintptr_t site;  // where the game set the matrix
    uintptr_t mesh;  // the mesh drawn by itself with it, 0 = something else
    int nth;         // of the parts like that in one call of the draw method
    bool taken;      // as Tree::taken
    D3DMATRIX root;  // against the object's own frame
    bool Like(const Part& p) const { return site == p.site && mesh == p.mesh; }
};

struct Moment {
    Pose pose;
    std::vector<Tree> trees;
    std::vector<Strip> strips;
    std::vector<Part> parts;
    std::vector<float> points;
    void Clear() {
        trees.clear();
        strips.clear();
        parts.clear();
        points.clear();
    }
};

// Whether an object is shown on its way, or why it is drawn where it is now.
enum Verdict : int {
    GLIDES,
    NO_BETWEENS,  // the camera has none either: a menu, a warp, a snap turn
    NO_LAST,      // it was not there in the picture before
    LONG_STEP,
    WIDE_TURN,
    VERDICTS
};

struct Record {
    uintptr_t object = 0, table = 0;
    uint16_t id = 0;        // NO_ID for a loose thing
    size_t entry = 0;       // its class in CLASSES
    unsigned opened = 0;    // the last picture it was drawn for, 0 = none
    bool has_last = false;  // Last() is from the picture before that one
    float step = 0.0f;      // how far it came between the two, units
    int32_t turn = 0;       // and how far it turned, the short way round
    D3DMATRIX from_world = {};  // inverse of its frame now
    int now = 0;
    Moment moments[2];

    // Made once for a picture, before anything of the object is drawn (Judge).
    unsigned judged = 0;    // for that picture
    Verdict verdict = NO_LAST;
    int pictures = 0;       // of the smooth camera it is on its way in, 0 = drawn as it is now
    bool still = false;     // it neither moved nor turned
    // For each of them: the update's own state (all the way), its frame there,
    // and what takes a thing that goes along with it from now to there, in the world.
    bool whole[vrmod::kMaxPictures] = {};
    D3DMATRIX frames[vrmod::kMaxPictures] = {};
    D3DMATRIX moved[vrmod::kMaxPictures] = {};
    LimbsAs limbs = LIMBS_NO_GLIDE;  // LIMBS_BLENDED: as far as the object goes

    Moment& Now() { return moments[now]; }
    const Moment& Now() const { return moments[now]; }
    Moment& Last() { return moments[now ^ 1]; }
    const Moment& Last() const { return moments[now ^ 1]; }
    void Start(uintptr_t o, uintptr_t t, uint16_t i, size_t e) {
        object = o;
        table = t;
        id = i;
        entry = e;
        opened = judged = 0;
        limbs = LIMBS_NO_GLIDE;
        moments[0].Clear();
        moments[1].Clear();
    }
};
constexpr uint16_t NO_ID = 0xFFFF;  // of those without one; every entity begins with it (0x007BA278)
constexpr int RECORDS = 160;  // a room full and the missiles in the air, or Dark Falz with 80 Darvants
inline Record records[RECORDS];

// Counts the pictures presented. The game's own counter (0x00A9C4EC) also counts
// the updates it does not draw.
inline unsigned picture = 2;

// The setting is on, and asks for the limbs as well (2); latched for the scene.
inline bool active = false;
inline bool with_limbs = false;
inline bool installed = false;
// Whether the smoothing acts on the class of this entry of CLASSES.
inline bool Acts(size_t entry) {
    return CLASSES[entry].smoothed;
}
// What the game draws now goes into the scene's own pictures (OnScene).
inline bool (*into_scene)() = nullptr;

// The smooth camera's pictures of this scene, as it has them (OnCamera): how many
// have a camera on its way, 0 = none, and where on the way each stands.
inline int pictures_between = 0;
inline float between[vrmod::kMaxPictures] = {};
// Where this update's camera stands.
inline float camera_at[3] = {};
// Limbs further away than this step with the game, where the class has no distance
// of its own: too small to see, and the time goes with the number of vertices.
constexpr float LIMBS_WITHIN = 160.0f;  // units, about 18 m
// Updates of the game since the last picture presented, this one included. Its
// frame skip options leave out up to three.
inline int updates = 0;
constexpr int MAX_UPDATES = 4;

// More than this is a jump, not a movement: a wolf's first appearance (97 units),
// a Mothmant put elsewhere (35). A Hildebear's leap is 22.4 in every update. A class
// can have a limit of its own (ClassEntry::step).
constexpr float MAX_STEP = 30.0f;                 // units in one update
constexpr int32_t MAX_TURN = 135 * 65536 / 360;  // beyond it the short way round is a guess

// The world matrix the running draw has set last.
enum MatrixOf : int {
    NOTHING,  // none yet, or the identity after a quad
    TREE,     // the root of Current::tree
    PART      // Current::world
};

// Whose draw is running.
struct Current {
    Record* record = nullptr;
    int tree = -1;         // in Moment::trees, -1 = none, or not known
    int next_partner = 0;  // where to look first for a strip's partner
    unsigned serial = 0;   // that tree's tree_serial
    MatrixOf matrix = NOTHING;
    unsigned correction = 0;  // the one for that matrix (Correction::serial), 0 = not made yet
    int part = -1;            // PART: in Moment::parts, -1 = nothing drawn with it yet
    size_t first_part = 0;    // of this call, in Moment::parts
    uintptr_t site = 0;
    uintptr_t mesh = 0;       // drawn by itself since the last tree began, 0 = none
    D3DMATRIX world = {};
};
inline Current current;
inline unsigned tree_serial = 0;

// The strip whose draw is running, when its vertices are on their way (OnStrip).
struct Limb {
    const void* data = nullptr;     // the game's vertices, null = no such strip
    const float* before = nullptr;  // an update ago, in the last Moment::points
    UINT vertices = 0, stride = 0;
    int floats = 0;                 // of each in `before`
    bool normals = false;
    bool claimed = false;           // the draw goes into the pictures of the scene (ClaimDraw)
    int made = -1;                  // the picture whose vertices limb_vertices holds
};
inline Limb limb;
// One strip for one picture: a draw has copied it before the next one's is made.
inline std::vector<uint8_t> limb_vertices;

// The target marker whose draw is running (MarkerScope).
struct Marker {
    const Record* record = nullptr;  // of the enemy it is on, null = none on its way
    const float* at = nullptr;       // its point in the world, in the game's object
    unsigned correction = 0;         // the one made for it (Correction::serial), 0 = none yet
};
inline Marker marker;

// The record of an entity by its id, if it was opened for this picture.
inline const Record* ById(uint16_t id) {
    for (const Record& r : records)
        if (id != NO_ID && r.object != 0 && r.opened == picture && r.id == id)
            return &r;
    return nullptr;
}


// ---- Whose draw it is -----------------------------------------------------------

// This call of a draw method goes into the scene the player sees.
inline bool InScene(uintptr_t object) {
    return (Read<uint32_t>(WALK_STATE_ADDR) & (WALK_SCENE | WALK_SHADOW)) == WALK_SCENE &&
           (Read<uint16_t>(object + OBJECT_FLAGS_OFFSET) & OBJECT_IN_SHADOW_WALK) == 0 && into_scene();
}

// The record of an object whose draw begins, or null when the table is full. The
// first draw for a picture takes the object's place and facing, also when the
// game then draws nothing (off screen, or left for the late pass).
inline Record* Open(size_t entry, uintptr_t object) {
    const uintptr_t table = Read<uintptr_t>(object);
    // Loose things can be smaller than an entity, and have other fields there.
    const bool loose = CLASSES[entry].kind != BODY;
    const uint16_t id = loose ? NO_ID : Read<uint16_t>(object + OBJECT_ID_OFFSET);
    Record* r = nullptr;
    Record* spare = nullptr;  // an unused one, else the one unseen for longest
    for (Record& x : records) {
        if (x.object == object) {
            r = &x;
            break;
        }
        const unsigned unseen = x.object == 0 ? ~0u : picture - x.opened;
        if (unseen > 1 && (spare == nullptr || (spare->object != 0 && unseen > picture - spare->opened)))
            spare = &x;
    }
    if (r == nullptr && spare == nullptr) {
        return nullptr;
    }
    if (r == nullptr || r->table != table || r->id != id) {
        // Not seen before, or another object where one has been.
        r = r != nullptr ? r : spare;
        r->Start(object, table, id, entry);
    }
    if (r->opened == picture)
        return r;

    r->has_last = r->opened == picture - 1;
    r->opened = picture;
    if (!r->has_last)
        r->moments[r->now ^ 1].Clear();
    Pose& pose = r->Now().pose;
    pose = Pose();  // a loose thing's, always
    if (!loose) {
        memcpy(pose.at, reinterpret_cast<const float*>(object + gamecam::ENTITY_POS_OFFSET), sizeof(pose.at));
        pose.facing = Read<int32_t>(object + gamecam::ENTITY_FACING_OFFSET);
    }
    r->from_world = vrmod::RigidInverse(FrameOf(pose));
    r->step = 0.0f;
    r->turn = 0;
    if (r->has_last) {
        const Pose& last = r->Last().pose;
        const float x = pose.at[0] - last.at[0], y = pose.at[1] - last.at[1], z = pose.at[2] - last.at[2];
        r->step = sqrtf(x * x + y * y + z * z);
        r->turn = (int16_t)(uint16_t)((uint32_t)pose.facing - (uint32_t)last.facing);
    }
    return r;
}

// Where on the way the smooth camera's picture k has the objects.
inline float FractionOf(int k) {
    return between[k];
}

// The longest way between two pictures that counts as a movement, for an object of
// this class and for each root it draws.
inline float StepLimit(size_t entry) {
    const float most = CLASSES[entry].step != 0.0f ? CLASSES[entry].step : MAX_STEP;
    return most * (updates < 1 ? 1 : updates > MAX_UPDATES ? MAX_UPDATES : updates);
}

// Whether an object is on its way in the pictures of the scene being drawn: it was
// judged for this scene, with as many pictures as it has.
inline bool Glides(const Record& r) {
    return r.judged == picture && r.pictures != 0 && r.pictures == pictures_between;
}

inline LimbsAs JudgeLimbs(const Record& r) {
    const ClassEntry& c = CLASSES[r.entry];
    // A swarm's models are one model, posed once for all of them. The Darvants' has a
    // bone that turns by steps and starts over after a quarter turn (0x004611E0): on
    // the way from the last step to the first it would turn back.
    if (!with_limbs || c.kind == SWARM)
        return LIMBS_LEVEL;
    if (r.verdict != GLIDES)
        return LIMBS_NO_GLIDE;
    if (c.kind == LOOSE)  // no distance test: their place is not known; most are small, or part of a scene
        return LIMBS_BLENDED;
    const float within = c.limbs_within != 0.0f ? c.limbs_within : LIMBS_WITHIN;
    const float* const at = r.Now().pose.at;
    const float x = at[0] - camera_at[0], y = at[1] - camera_at[1], z = at[2] - camera_at[2];
    return x * x + y * y + z * z <= within * within ? LIMBS_BLENDED : LIMBS_FAR;
}

// Decides for this picture whether an object is shown on its way, and where: before
// its first draw, so that no part of it is judged by itself. There is no waiting
// after a refusal, and no rule about the step before: the first step of a leap is
// as long as the next.
inline void Judge(Record& r) {
    r.judged = picture;
    r.pictures = 0;
    r.verdict = pictures_between == 0                     ? NO_BETWEENS
                : !r.has_last                             ? NO_LAST
                : !(r.step <= StepLimit(r.entry))         ? LONG_STEP
                : r.turn > MAX_TURN || r.turn < -MAX_TURN ? WIDE_TURN
                                                          : GLIDES;
    if (r.verdict == GLIDES) {
        const Pose& now = r.Now().pose;
        const Pose& last = r.Last().pose;
        r.pictures = pictures_between;
        r.still = r.step == 0.0f && r.turn == 0;
        for (int k = 0; k < r.pictures; k++) {
            const float f = FractionOf(k);
            r.whole[k] = f >= 1.0f;
            if (r.still || r.whole[k]) {
                r.frames[k] = FrameOf(now);
                r.moved[k] = vrmod::Identity();
                continue;
            }
            float at[3];
            for (int i = 0; i < 3; i++)
                at[i] = last.at[i] + (now.at[i] - last.at[i]) * f;
            r.frames[k] = FrameOf(at, (int16_t)last.facing + r.turn * f);
            r.moved[k] = vrmod::Multiply(r.from_world, r.frames[k]);
        }
    }
    r.limbs = JudgeLimbs(r);
}

// Around the game's draw method: notes the object, and puts the one before back,
// because some draws draw other objects inside themselves.
class Bracket {
public:
    Bracket(size_t entry, void* self) : before_(current) {
        if (!active)
            return;
        current = Current();
        limb.data = nullptr;
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        const bool scene = InScene(object);
        if (!scene)
            return;
        {
            current.record = Open(entry, object);
        }
        if (current.record == nullptr)
            return;
        current.first_part = current.record->Now().parts.size();
        if (Acts(entry) && current.record->judged != picture) {
            Judge(*current.record);
        }
    }
    ~Bracket() {
        current = before_;
        limb.data = nullptr;
        // A tree of an object inside this one's draw has taken over the count of
        // strips per chunk; what is left of the outer tree cannot be told apart.
        if (current.tree >= 0 && current.serial != tree_serial) {
            current.tree = -1;
            current.matrix = current.matrix == TREE ? NOTHING : current.matrix;
        }
    }
    Bracket(const Bracket&) = delete;
    Bracket& operator=(const Bracket&) = delete;

private:
    const Current before_;
};

using DrawFn = void(__fastcall*)(void* self, void* edx);

// One wrapper for each class, which so knows the game's method without looking it
// up: an entry is swapped only while it holds exactly that method.
template <size_t N>
void __fastcall DrawWrapper(void* self, void* edx) {
    const Bracket bracket(N, self);
    reinterpret_cast<DrawFn>(CLASSES[N].draw)(self, edx);
}

constexpr bool SWAP_ALL = false;

template <size_t N>
constexpr DrawFn WrapperOf() {
    if constexpr (SWAP_ALL || CLASSES[N].smoothed)
        return &DrawWrapper<N>;
    else
        return nullptr;
}

inline void SwapEntry(const ClassEntry& entry, DrawFn wrapper) {
    if (wrapper == nullptr)
        return;
    auto* const slot = reinterpret_cast<uintptr_t*>(entry.table + DRAW_ENTRY);
    DWORD protect;
    const bool readable = diag::Accessible(entry.table + DRAW_ENTRY, sizeof(*slot), false);
    if (readable && *slot == entry.draw && VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protect)) {
        *slot = reinterpret_cast<uintptr_t>(wrapper);
        VirtualProtect(slot, sizeof(*slot), protect, &protect);
        return;
    }
}

template <size_t... N>
inline void SwapEntries(std::index_sequence<N...>) {
    (SwapEntry(CLASSES[N], WrapperOf<N>()), ...);
}

// A scene begins. on: the smooth camera has room for more than one picture.
// scene_target: tells whether draws now go into the scene's own pictures. The
// entries stay swapped once they are; with the setting off again the wrappers
// only pass the call on.
inline void OnScene(bool on, bool (*scene_target)()) {
    active = on && vrmod::config.smooth_characters > 0;
    with_limbs = active && vrmod::config.smooth_characters > 1;
    current = Current();
    pictures_between = 0;
    updates++;
    if (!active || installed)
        return;
    into_scene = scene_target;
    installed = true;
    SwapEntries(std::make_index_sequence<CLASS_COUNT>());
}

// After OnScene, once the smooth camera's pictures of the scene are known. n: how
// many have a camera on its way, 0 = none; fractions: where each stands; at: this
// update's camera in the world.
inline void OnCamera(int n, const float* fractions, const float at[3]) {
    pictures_between = n;
    memcpy(camera_at, at, sizeof(camera_at));
    for (int k = 0; k < n; k++)
        between[k] = fractions[k];
}

// ---- What it draws ----------------------------------------------------------------

// Walks a tree as the game is about to, reading only. False when a bone cannot be
// read or there is no end to them.
constexpr int MAX_BONES = 1024;
constexpr int MAX_DEPTH = 128;
inline bool Fingerprint(uintptr_t tree, uint64_t& out) {
    uint64_t hash = 14695981039346656037ull;  // FNV-1a, a word at a time
    const auto mix = [&hash](uint32_t v) { hash = (hash ^ v) * 1099511628211ull; };
    mix((Read<uint32_t>(DRAW_FLAGS_ADDR) & DRAW_ALL_HALVES) != 0 ? ALL_HALVES : Read<uint32_t>(MESH_HALVES_ADDR));
    mix(Read<uint32_t>(OTHER_MESH_ROUTINE_ADDR));
    uintptr_t waiting[MAX_DEPTH];
    int depth = 0, bones = 0;
    for (uintptr_t bone = tree; bone != 0;) {
        if (++bones > MAX_BONES || (bone & 3) != 0 || !Readable(bone, BONE_SIZE))
            return false;
        mix((uint32_t)bone);
        mix(Read<uint32_t>(bone + BONE_MESH_OFFSET));
        mix(Read<uint32_t>(bone + BONE_FLAGS_OFFSET) & (BONE_HIDDEN | BONE_NO_CHILDREN));
        const uintptr_t child = Read<uintptr_t>(bone + BONE_CHILD_OFFSET);
        const uintptr_t next = Read<uintptr_t>(bone + BONE_NEXT_OFFSET);
        if (child != 0 && next != 0) {
            if (depth == MAX_DEPTH)
                return false;
            waiting[depth++] = next;
        }
        bone = child != 0 ? child : next != 0 ? next : depth > 0 ? waiting[--depth] : 0;
    }
    out = hash;
    return true;
}

// The tree whose draw begins, from the arguments on the stack; 0 = not one of
// the known ways here.
inline uintptr_t TreeFromStack(const uintptr_t* slot) {
    if (slot[TREE_START_CALLER_WORD] != TREE_START_CALLER)
        return 0;
    for (const TreeCaller& c : TREE_CALLERS)
        if (slot[TREE_CALLER_WORD] == c.ret)
            return slot[c.tree_word];
    return 0;
}

inline void BeginTree(const uintptr_t* slot) {
    Record& r = *current.record;
    current.tree = -1;
    current.mesh = slot[TREE_START_CALLER_WORD] == TREE_START_CALLER && slot[TREE_CALLER_WORD] == MESH_START_CALLER
                       ? slot[MESH_WORD] : 0;
    const uintptr_t tree = TreeFromStack(slot);
    if (tree == 0) {
        return;
    }
    Moment& now = r.Now();
    Tree t = {};
    t.tree = tree;
    t.partner = -1;
    t.first_strip = now.strips.size();
    t.readable = Fingerprint(tree, t.fingerprint);
    if (!t.readable) {
        return;
    }
    for (const Tree& x : now.trees)
        t.nth += x.tree == tree ? 1 : 0;
    if (r.has_last && CLASSES[r.entry].kind != SWARM) {  // of a swarm: once the root is known (ClaimDraw)
        const std::vector<Tree>& last = r.Last().trees;
        for (size_t i = 0; i < last.size() && t.partner < 0; i++)
            if (last[i].tree == tree && last[i].nth == t.nth)
                t.partner = (int)i;
        t.same_shape = t.partner >= 0 && last[t.partner].fingerprint == t.fingerprint;
    }
    t.limbs = r.limbs != LIMBS_BLENDED ? r.limbs
              : !Glides(r)             ? LIMBS_NO_GLIDE
              : !t.same_shape          ? LIMBS_TREE
                                       : LIMBS_BLENDED;
    current.tree = (int)now.trees.size();
    current.next_partner = 0;
    current.serial = ++tree_serial;
    now.trees.push_back(t);
}

// The game sets a world matrix; slot = where its return address lies.
inline void OnWorldTransform(const D3DMATRIX& m, const uintptr_t* slot) {
    if (current.record == nullptr)
        return;
    if (slot[0] == TREE_START_SITE) {
        current.matrix = NOTHING;
        BeginTree(slot);
        return;
    }
    if (slot[0] == QUAD_RESET_SITE) {
        current.matrix = NOTHING;
        return;
    }
    if (slot[0] == ROOT_MATRIX_SITE && current.tree >= 0) {
        Tree& t = current.record->Now().trees[current.tree];
        if (!t.root_known) {
            t.root = vrmod::Multiply(m, current.record->from_world);
            t.root_known = true;
        }
        if (current.matrix != TREE) {
            current.matrix = TREE;
            current.correction = 0;
        }
        return;
    }
    // Only what is drawn with it counts as a part (ClaimDraw): the flat quads'
    // drawer sets the last tree's root first, and draws nothing with that.
    if (!Acts(current.record->entry) ||
        (current.matrix == PART && current.site == slot[0] && memcmp(&current.world, &m, sizeof(m)) == 0))
        return;
    current.matrix = PART;
    current.correction = 0;
    current.part = -1;
    current.site = slot[0];
    current.world = m;
}

// How many strips came from a chunk in the running tree. An entry of another tree
// counts as empty.
struct Seen {
    uintptr_t chunk;
    unsigned serial;
    int strips;
};
constexpr unsigned SEEN_BITS = 10;
constexpr unsigned SEEN_SIZE = 1u << SEEN_BITS;
constexpr unsigned SEEN_PROBES = 64;
inline Seen seen[SEEN_SIZE] = {};

inline int NthOfChunk(uintptr_t chunk) {
    unsigned i = ((uint32_t)chunk * 2654435761u) >> (32 - SEEN_BITS);
    for (unsigned n = 0; n < SEEN_PROBES; n++, i = (i + 1) & (SEEN_SIZE - 1)) {
        Seen& s = seen[i];
        if (s.serial != tree_serial)
            s = {chunk, tree_serial, 0};
        if (s.chunk == chunk)
            return s.strips++;
    }
    return -1;
}

inline const StripSite* StripSiteOf(uintptr_t ret) {
    static size_t last = 0;  // most strips come from the routine of the one before
    if (STRIP_SITES[last].ret == ret)
        return &STRIP_SITES[last];
    for (size_t i = 0; i < sizeof(STRIP_SITES) / sizeof(STRIP_SITES[0]); i++)
        if (STRIP_SITES[i].ret == ret) {
            last = i;
            return &STRIP_SITES[i];
        }
    return nullptr;
}

// The same strip in the moment before: usually the one after the last found.
inline int StripPartner(const Moment& last, const Tree& partner, uintptr_t chunk, int nth) {
    const int count = (int)partner.strips;
    for (int n = 0, i = current.next_partner; n < count; n++, i++) {
        i = i >= count ? 0 : i;
        const Strip& s = last.strips[partner.first_strip + i];
        if (s.chunk == chunk && s.nth == nth) {
            current.next_partner = i + 1;
            return (int)partner.first_strip + i;
        }
    }
    return -1;
}

// Keeps a strip of the running tree; its place in Moment::strips, or -1.
inline int KeepStrip(D3DPRIMITIVETYPE type, UINT vertices, const void* data, UINT stride, DWORD fvf,
                     const uintptr_t* slot) {
    Record& r = *current.record;
    const StripSite* const site = StripSiteOf(slot[0]);
    if (site == nullptr) {
        return -1;
    }
    if (current.tree < 0) {
        return -1;
    }
    Strip s = {};
    s.chunk = slot[site->chunk_word];
    // Chunks are rows of 16-bit words, so an even address is all there is to ask.
    const bool good = (s.chunk & 1) == 0 && Readable(s.chunk, 6) && Read<uint8_t>(s.chunk) == site->type;
    s.nth = good ? NthOfChunk(s.chunk) : -1;
    s.floats = (fvf & D3DFVF_NORMAL) != 0 ? 6 : 3;
    if (s.nth < 0 || data == nullptr || (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ ||
        stride < s.floats * sizeof(float)) {
        return -1;
    }
    s.type = type;
    s.vertices = vertices;
    s.stride = stride;
    s.fvf = fvf;
    Moment& now = r.Now();
    Tree& t = now.trees[current.tree];
    s.partner = t.partner >= 0 ? StripPartner(r.Last(), r.Last().trees[t.partner], s.chunk, s.nth) : -1;
    s.first = now.points.size();
    now.points.resize(s.first + size_t(vertices) * s.floats);
    float* to = now.points.data() + s.first;
    const uint8_t* from = static_cast<const uint8_t*>(data);
    for (UINT i = 0; i < vertices; i++, to += s.floats, from += stride)
        memcpy(to, from, s.floats * sizeof(float));
    now.strips.push_back(s);
    t.strips++;
    return (int)now.strips.size() - 1;
}

// Makes a strip of the running tree the one that is on its way, if it is.
inline void TakeLimb(const Record& r, const Strip& s, const void* data) {
    const Tree& t = r.Now().trees[current.tree];
    // Without the tree's own matrix the draw is not moved by the tree's way.
    LimbsAs as = t.limbs == LIMBS_BLENDED && current.matrix != TREE ? LIMBS_TREE : t.limbs;
    if (as == LIMBS_BLENDED && (s.partner < 0 || !s.SameKind(r.Last().strips[s.partner])))
        as = LIMBS_STRIP;
    if (as != LIMBS_BLENDED)
        return;
    limb.data = data;
    limb.before = r.Last().points.data() + r.Last().strips[s.partner].first;
    limb.vertices = s.vertices;
    limb.stride = s.stride;
    limb.floats = s.floats;
    // The strips' two formats with a normal, 0x52 and 0x152.
    limb.normals = s.fvf == (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE) ||
                   s.fvf == (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    limb.claimed = false;
    limb.made = -1;
}

// The game draws from its own memory (DrawPrimitiveUP); slot as above.
inline void OnStrip(D3DPRIMITIVETYPE type, UINT vertices, const void* data, UINT stride, DWORD fvf,
                    const uintptr_t* slot) {
    if (current.record == nullptr)
        return;
    limb.data = nullptr;
    int kept;
    {
        kept = KeepStrip(type, vertices, data, stride, fvf, slot);
    }
    if (kept < 0)
        return;
    const Record& r = *current.record;
    TakeLimb(r, r.Now().strips[kept], data);
}

// The strip on its way at f, 0 = as it was an update ago: positions and normals
// between the two, everything else the game's of now. A normal gets the length it
// has now; where the two point nearly opposite ways it stays as it is.
inline void MakeLimb(float f) {
    const size_t bytes = size_t(limb.vertices) * limb.stride;
    if (limb_vertices.size() < bytes)
        limb_vertices.resize(bytes);
    memcpy(limb_vertices.data(), limb.data, bytes);
    uint8_t* at = limb_vertices.data();
    const float* a = limb.before;
    if (f <= 0.0f) {  // bit for bit, which the sum below is not
        const size_t size = (limb.normals ? 6 : 3) * sizeof(float);
        for (UINT i = 0; i < limb.vertices; i++, at += limb.stride, a += limb.floats)
            memcpy(at, a, size);
        return;
    }
    const uint8_t* from = static_cast<const uint8_t*>(limb.data);
    for (UINT i = 0; i < limb.vertices; i++, at += limb.stride, from += limb.stride, a += limb.floats) {
        const float* const b = reinterpret_cast<const float*>(from);
        float* const v = reinterpret_cast<float*>(at);
        for (int c = 0; c < 3; c++)
            v[c] = a[c] + (b[c] - a[c]) * f;
        if (!limb.normals)
            continue;
        const float x = a[3] + (b[3] - a[3]) * f, y = a[4] + (b[4] - a[4]) * f, z = a[5] + (b[5] - a[5]) * f;
        const float now2 = b[3] * b[3] + b[4] * b[4] + b[5] * b[5], between2 = x * x + y * y + z * z;
        if (!(between2 > 0.01f * now2))
            continue;
        const float scale = sqrtf(now2 / between2);
        v[3] = x * scale;
        v[4] = y * scale;
        v[5] = z * scale;
    }
}

// The vertices for picture k of the draw that is running, asked for once for each
// eye: `data`, the game's own, unless they are a strip's that is on its way there.
inline const void* Vertices(const void* data, int k) {
    if (limb.data == nullptr || limb.data != data || !limb.claimed || current.record == nullptr ||
        current.record->whole[k])
        return data;
    if (limb.made != k) {
        MakeLimb(FractionOf(k));
        limb.made = k;
    }
    return limb_vertices.data();
}

// ---- Where it is shown -------------------------------------------------------------

// Takes the scale off a matrix; it lies nearest to the vertices, so it is the
// length of the rows. False when something other than a turn and a shift is left.
inline bool TakeScaleOff(const D3DMATRIX& m, D3DMATRIX& stiff) {
    stiff = m;
    float (&r)[4][4] = stiff.m;
    for (int i = 0; i < 3; i++) {
        const float length = sqrtf(r[i][0] * r[i][0] + r[i][1] * r[i][1] + r[i][2] * r[i][2]);
        if (!(length > 1e-6f))
            return false;
        for (int j = 0; j < 3; j++)
            r[i][j] /= length;
    }
    // The third row of a turn is the first two's cross product.
    const float x = r[0][1] * r[1][2] - r[0][2] * r[1][1] - r[2][0];
    const float y = r[0][2] * r[1][0] - r[0][0] * r[1][2] - r[2][1];
    const float z = r[0][0] * r[1][1] - r[0][1] * r[1][0] - r[2][2];
    const float skew = r[0][0] * r[1][0] + r[0][1] * r[1][1] + r[0][2] * r[1][2];
    return x * x + y * y + z * z < 1e-4f && skew * skew < 1e-4f;
}

struct Quaternion {
    float v[4];  // x, y, z, w
};
inline Quaternion TurnOf(const D3DMATRIX& m) {
    const float (&r)[4][4] = m.m;
    Quaternion q;
    const float trace = r[0][0] + r[1][1] + r[2][2];
    if (trace > 0.0f) {
        const float s = 2.0f * sqrtf(trace + 1.0f);
        q = {{(r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s, 0.25f * s}};
    } else {
        const int a = r[0][0] > r[1][1] && r[0][0] > r[2][2] ? 0 : r[1][1] > r[2][2] ? 1 : 2;
        const int b = (a + 1) % 3, c = (a + 2) % 3;
        const float s = 2.0f * sqrtf(1.0f + r[a][a] - r[b][b] - r[c][c]);
        q.v[a] = 0.25f * s;
        q.v[b] = (r[b][a] + r[a][b]) / s;
        q.v[c] = (r[c][a] + r[a][c]) / s;
        q.v[3] = (r[c][b] - r[b][c]) / s;
    }
    return q;
}

// From one stiff matrix to another: the turn on its arc, the shift in a line.
struct Way {
    Quaternion from, to;
    float angle;  // half the turn between them, radians
    float at[3], step[3];
};
// False when it is too far for one movement.
inline bool FindWay(const D3DMATRIX& from, const D3DMATRIX& to, float most, Way& way) {
    way.from = TurnOf(from);
    way.to = TurnOf(to);
    float dot = 0.0f, step = 0.0f;
    for (int i = 0; i < 4; i++)
        dot += way.from.v[i] * way.to.v[i];
    if (dot < 0.0f)  // the same turn, the other way round
        for (float& v : way.to.v)
            v = -v;
    dot = fabsf(dot);
    way.angle = dot < 1.0f ? acosf(dot) : 0.0f;
    for (int i = 0; i < 3; i++) {
        way.at[i] = from.m[3][i];
        way.step[i] = to.m[3][i] - from.m[3][i];
        step += way.step[i] * way.step[i];
    }
    return way.angle <= MAX_TURN * (3.14159265f / 65536.0f) && step <= most * most;
}
inline D3DMATRIX OnWay(const Way& way, float f) {
    float a = 1.0f - f, b = f;
    if (way.angle > 0.01f) {
        const float s = 1.0f / sinf(way.angle);
        a = sinf(way.angle * a) * s;
        b = sinf(way.angle * b) * s;
    }
    float q[4], length = 0.0f;
    for (int i = 0; i < 4; i++) {
        q[i] = way.from.v[i] * a + way.to.v[i] * b;
        length += q[i] * q[i];
    }
    length = 1.0f / sqrtf(length);
    const float x = q[0] * length, y = q[1] * length, z = q[2] * length, w = q[3] * length;
    D3DMATRIX m = vrmod::Identity();
    m._11 = 1.0f - 2.0f * (y * y + z * z);
    m._12 = 2.0f * (x * y - z * w);
    m._13 = 2.0f * (x * z + y * w);
    m._21 = 2.0f * (x * y + z * w);
    m._22 = 1.0f - 2.0f * (x * x + z * z);
    m._23 = 2.0f * (y * z - x * w);
    m._31 = 2.0f * (x * z - y * w);
    m._32 = 2.0f * (y * z + x * w);
    m._33 = 1.0f - 2.0f * (x * x + y * y);
    m._41 = way.at[0] + way.step[0] * f;
    m._42 = way.at[1] + way.step[1] * f;
    m._43 = way.at[2] + way.step[2] * f;
    return m;
}

// Equal but for the rounding: the game takes a root through its view and back.
inline bool SameRoot(const D3DMATRIX& a, const D3DMATRIX& b) {
    constexpr float SAME_TURN = 0.00005f, SAME_PLACE = 0.002f;  // units
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 3; j++)
            if (!(fabsf(a.m[i][j] - b.m[i][j]) < (i < 3 ? SAME_TURN : SAME_PLACE)))
                return false;
    return true;
}

// For the draws with one matrix: what takes them from where they are now to where
// each picture has them, in the world. It goes between the game's world matrix and
// the view (stereo::ObjectView).
struct Correction {
    unsigned serial = 0;  // a new one for each, 0 = none yet
    bool any = false;     // some picture has them elsewhere than now
    bool whole[vrmod::kMaxPictures] = {};  // drawn as they are in that picture, not moved
    D3DMATRIX moved[vrmod::kMaxPictures] = {};
};
inline Correction correction;


// root: of those draws, against the object's own frame; before: the same an
// update ago, null = not known. With R(k) = the root on its way and E(k) = the
// object's frame, a vertex belongs at R(k) x E(k) instead of root x E(now), so it
// is moved by inverse(E(now)) x inverse(root) x R(k) x E(k). R(k) keeps the scale of
// now, which so drops out: the rest is stiff, and no scaled matrix is inverted.
inline void Correct(const Record& r, const D3DMATRIX& root, const D3DMATRIX* before) {
    correction.serial++;
    correction.any = false;
    D3DMATRIX to, from;
    Way way = {};
    bool blend = false;
    if (before != nullptr && !SameRoot(root, *before)) {
        blend = TakeScaleOff(root, to) && TakeScaleOff(*before, from) && FindWay(from, to, StepLimit(r.entry), way);
        // The Darvants' shadows turn by steps that start over as their models' bone does.
        if (CLASSES[r.entry].kind == SWARM && current.matrix == PART) {
            way.from = way.to;
            way.angle = 0.0f;
        }
    }
    const D3DMATRIX from_root = blend ? vrmod::Multiply(r.from_world, vrmod::RigidInverse(to)) : D3DMATRIX();
    for (int k = 0; k < r.pictures; k++) {
        correction.whole[k] = r.whole[k] || (r.still && !blend);
        if (correction.whole[k])
            continue;
        correction.any = true;
        correction.moved[k] =
            blend ? vrmod::Multiply(vrmod::Multiply(from_root, OnWay(way, FractionOf(k))), r.frames[k]) : r.moved[k];
    }
}

// Around the draw of the game's target marker, or of the mod's second one: two
// models at a point on the enemy, which face the camera. They are shifted by what
// their enemy is moved by, and not turned. follows: the point is the enemy's place
// of this update. It is read when the first model is drawn, since the game's draw
// sets it itself. An enemy that is not on its way: the marker stays as it is.
class MarkerScope {
public:
    MarkerScope(bool follows, uint16_t id, const void* object, const float* at) : before_(marker) {
        marker = Marker();
        if (!follows || !active || !InScene(reinterpret_cast<uintptr_t>(object)))
            return;
        const Record* const r = ById(id);
        if (r == nullptr || r->judged != picture || !Glides(*r))
            return;
        marker.record = r;
        marker.at = at;
    }
    ~MarkerScope() { marker = before_; }
    MarkerScope(const MarkerScope&) = delete;
    MarkerScope& operator=(const MarkerScope&) = delete;

private:
    const Marker before_;
};

inline void CorrectMarker() {
    const Record& r = *marker.record;
    const float x = marker.at[0], y = marker.at[1], z = marker.at[2];
    marker.correction = ++correction.serial;
    correction.any = false;
    for (int k = 0; k < r.pictures; k++) {
        correction.whole[k] = r.whole[k] || r.still;
        if (correction.whole[k])
            continue;
        const D3DMATRIX& m = r.moved[k];
        D3DMATRIX& shift = correction.moved[k];
        shift = vrmod::Identity();
        shift._41 = x * m._11 + y * m._21 + z * m._31 + m._41 - x;
        shift._42 = x * m._12 + y * m._22 + z * m._32 + m._42 - y;
        shift._43 = x * m._13 + y * m._23 + z * m._33 + m._43 - z;
        correction.any = true;
    }
}

// Which of a swarm this one is: the one like it that was nearest a picture ago, near
// enough for one movement, and not yet taken by another. By number they cannot be
// told apart: when one goes, all behind it move up. -1 = none.
template <typename T, typename IsLike>
inline int Nearest(std::vector<T>& last, const D3DMATRIX& root, float most, IsLike is_like) {
    int nearest = -1;
    float least = most * most;
    for (size_t i = 0; i < last.size(); i++) {
        const D3DMATRIX& m = last[i].root;
        const float x = m._41 - root._41, y = m._42 - root._42, z = m._43 - root._43;
        const float d2 = x * x + y * y + z * z;
        if (d2 <= least && !last[i].taken && is_like(last[i])) {
            nearest = (int)i;
            least = d2;
        }
    }
    if (nearest >= 0)
        last[nearest].taken = true;
    return nearest;
}

// Whose view a draw is seen through. OTHER: it belongs to no object that is
// smoothed, nor to such an object's marker. AS_NOW: to one, and the scene's own view is right for it.
enum class Claim { OTHER, AS_NOW, MOVED };

// A draw is about to go into the smooth camera's pictures. screen_vertices: they
// are on the screen already and use no matrix. MOVED: `correction` is the draw's.
inline Claim ClaimDraw(bool screen_vertices) {
    if (marker.record != nullptr && !screen_vertices) {
        if (marker.correction == 0 || marker.correction != correction.serial)
            CorrectMarker();
        return correction.any ? Claim::MOVED : Claim::AS_NOW;
    }
    if (current.record == nullptr || !Acts(current.record->entry))
        return Claim::OTHER;
    if (screen_vertices)
        return Claim::AS_NOW;
    limb.claimed = true;
    if (current.matrix == NOTHING) {
        return Claim::AS_NOW;
    }
    Record& r = *current.record;
    const bool new_part = current.matrix == PART && current.part < 0;
    const bool glides = Glides(r);
    if (!new_part && (!glides || (current.correction != 0 && current.correction == correction.serial)))
        return glides && correction.any ? Claim::MOVED : Claim::AS_NOW;

    std::vector<Part>& parts = r.Now().parts;
    if (new_part) {
        Part p = {current.site, current.site == ROOT_MATRIX_SITE ? current.mesh : 0, 0, false,
                  vrmod::Multiply(current.world, r.from_world)};
        for (size_t i = current.first_part; i < parts.size(); i++)
            p.nth += parts[i].Like(p) ? 1 : 0;
        current.part = (int)parts.size();
        parts.push_back(p);
        if (!glides)
            return Claim::AS_NOW;
    }
    // The same part in the picture before. Each call of the draw method counts its
    // parts anew: a fading enemy draws its shadow in both passes.
    const D3DMATRIX* before = nullptr;
    const bool swarm = CLASSES[r.entry].kind == SWARM;
    if (current.matrix == TREE) {
        Tree& t = r.Now().trees[current.tree];
        if (swarm && t.partner < 0)
            t.partner = Nearest(r.Last().trees, t.root, StepLimit(r.entry),
                                [&t](const Tree& x) { return x.root_known && x.tree == t.tree; });
        if (t.partner >= 0 && r.Last().trees[t.partner].root_known)
            before = &r.Last().trees[t.partner].root;
        Correct(r, t.root, before);
    } else {
        const Part& p = parts[current.part];
        std::vector<Part>& last = r.Last().parts;
        int partner = -1;
        if (swarm)
            partner = Nearest(last, p.root, StepLimit(r.entry), [&p](const Part& x) { return x.Like(p); });
        for (size_t i = 0; i < last.size() && !swarm && partner < 0; i++)
            if (last[i].Like(p) && last[i].nth == p.nth)
                partner = (int)i;
        if (partner >= 0)
            before = &last[partner].root;
        Correct(r, p.root, before);
    }
    current.correction = correction.serial;
    return correction.any ? Claim::MOVED : Claim::AS_NOW;
}

// A picture was presented: what is now becomes the moment before (nowhere else).
// An object that was not drawn for it keeps its old picture's number, by which it
// is known to be out of date.
inline void OnFrameEnd() {
    updates = pictures_between = 0;
    if (!installed)
        return;
    for (Record& r : records)
        if (r.object != 0 && r.opened == picture) {
            r.now ^= 1;
            r.Now().Clear();
        }
    picture++;
    range_count = range_last = 0;
    ranges[0] = Range();
}

}  // namespace smoothbodies
