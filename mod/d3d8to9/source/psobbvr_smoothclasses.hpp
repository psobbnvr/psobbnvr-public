#pragma once
// The characters behind [vr] smooth_characters: the class table (vtable) of
// every ordinary enemy and NPC, the draw method its entry +0x08 holds in the
// game's executable, and whether the smoothing acts on the class. Generated from
// the executable. Tables whose entry +0x0C is 0x007879E0 (the draw into the
// shadow map), and Monest and Astark, whose entry differs. Then what comes off an
// enemy and is drawn as models by an object of its own, and the bosses of
// Episode 1. Of the classes whose draw is the empty routine 0x0061CDB0 only the
// parts of bosses that can be aimed at are here.

#include <cstddef>
#include <cstdint>

namespace smoothbodies {

// What places the things an object draws.
enum ClassKind : uint8_t {
    BODY,   // the object, which stands at its +0x38 and faces its +0x60
    LOOSE,  // only their world matrices; nothing but table and flags is read of it
    SWARM   // the same, and they are many alike, told apart by where they are
};

struct ClassEntry {
    uintptr_t table;
    uintptr_t draw;
    bool smoothed;
    ClassKind kind;
    float step;          // the longest way in an update, units; 0 = MAX_STEP
    float limbs_within;  // where its limbs move in every picture, units; 0 = LIMBS_WITHIN
};

// Smoothed: the ordinary enemies of the Forest, the Caves, the Mines and the
// Ruins, what comes off them, the bosses there, and the NPCs. Not the enemies that
// only other episodes have. A class covers all its colours and difficulties,
// wherever it appears. The Forest's class tables are read from the create
// function the game's list of enemy types (0x009F9F00) names for each; Mothmants
// from 0x0051673C, which a Monest's update calls.
constexpr ClassEntry CLASSES[] = {
    // Enemies
    {0x00AFF860, 0x005126E8, true},  // Evil Shark, Pal Shark, Guil Shark
    {0x00AFFB20, 0x00515128, true},  // Hildebear, Hildeblue
    {0x00AFFD20, 0x00516A78, true},  // Mothmant
    {0x00AFFFE0, 0x0051A314, true},  // Monest
    {0x00B00260, 0x0051E534, true},  // Savage Wolf, Barbarous Wolf
    {0x00B00B60, 0x00524634, true},  // Grass Assassin
    {0x00B00DA0, 0x00526AB8, true},  // Rag Rappy, Al Rappy and the other Rappies
    {0x00B00FE0, 0x005297CC, true},  // Poison Lily, Nar Lily, Del Lily
    {0x00B014E0, 0x0052C940, true},  // loose part (Dubchic, Garanz, Dark Gunner)
    {0x00B01760, 0x00530A78, false},  // Ill Gill
    {0x00B01980, 0x0052C940, true},  // Bulclaw, loose part
    {0x00B01B40, 0x00531B60, true},  // Bulclaw, body
    {0x00B01D80, 0x005343FC, true},  // Claw
    {0x00B01FC0, 0x00535C4C, true},  // Booma, Gobooma, Gigobooma
    {0x00B02280, 0x00536D4C, true},  // Dark Belra
    {0x00B026E0, 0x0053A5C4, true},  // Chaos Bringer
    {0x00B02BE0, 0x0053EB90, true},  // Canadine
    {0x00B02DC0, 0x0053EB90, true},  // Canane
    {0x00B03400, 0x00545AC0, true},  // Dark Gunner
    {0x00B037A0, 0x0054781C, false},  // Del Depth
    {0x00B03BE0, 0x0054AA7C, false},  // Delbiter
    {0x00B03FA0, 0x0054FDE4, true},  // Delsaber
    {0x00B041E0, 0x00551944, true},  // Dimenian, La Dimenian, So Dimenian
    {0x00B04480, 0x0055346C, false},  // Dolmolm, Dolmdarl
    {0x00B04760, 0x005546D8, true},  // Dubchic, Gillchic
    {0x00B04CC0, 0x0055A3AC, false},  // Epsilon
    {0x00B04F20, 0x0055AF48, false},  // Epsilon, part
    {0x00B051C0, 0x0055CE54, false},  // Gee
    {0x00B054E0, 0x00562E50, false},  // Gibbles
    {0x00B05740, 0x00568894, false},  // Ul Gibbon, Zol Gibbon
    {0x00B05A20, 0x00569384, false},  // Gi Gue
    {0x00B05F80, 0x0056D5D0, true},  // Garanz
    {0x00B06320, 0x00573100, false},  // Mericarol, Mericus, Merikle
    {0x00B066E0, 0x00575460, false},  // Merillia, Meriltas
    {0x00B070C0, 0x0057A474, false},  // Morfos
    {0x00B074E0, 0x0057D358, true},  // Nano Dragon
    {0x00B07860, 0x00580D30, true},  // Pan Arms
    {0x00B07A60, 0x00584190, true},  // Hidoom, Migium
    {0x00B07E80, 0x0058958C, false},  // Recobox
    {0x00B08620, 0x0058D494, true},  // Sinow Beat, Sinow Gold (base class)
    {0x00B08820, 0x0058D494, true},  // Sinow Beat, Sinow Gold
    {0x00B08A20, 0x005902B0, true},  // Sinow Beat, Sinow Gold: the mirages
    {0x00B08D20, 0x00591940, false},  // a Sinow class with a branch for the Seabed (base class)
    {0x00B08F00, 0x00591940, false},  // a Sinow class with a branch for the Seabed
    {0x00B094E0, 0x00596264, true},  // Pofuilly Slime, Pouilly Slime
    {0x00B099C0, 0x0059A49C, true},  // Chaos Sorcerer, bit
    {0x00B09C60, 0x0059B400, true},  // Chaos Sorcerer
    {0x00B09F40, 0x0059E324, false},  // Sinow Berill, Sinow Spigell (one of two)
    {0x00B0A120, 0x0059E324, false},  // Sinow Berill, Sinow Spigell (one of two)
    {0x00B0A420, 0x005A3AE8, false},  // Astark
    {0x00B0A680, 0x005A59D8, false},  // Boota family
    {0x00B0A9C0, 0x005A6BCC, false},  // Dorphon
    {0x00B0ACA0, 0x005AC33C, false},  // Girtablulu
    {0x00B0AF40, 0x005AD708, false},  // Goran family
    {0x00B0B1C0, 0x005B1724, false},  // Yowie, Satellite Lizard
    {0x00B0B480, 0x005B25C8, false},  // Zu
    {0x00B0B6A0, 0x005B6864, false},  // Merissa
    // NPCs
    {0x00B1D580, 0x00606FC8, true},
    {0x00B1D800, 0x00604694, true},  // quest NPC with a player's body
    {0x00B1DA00, 0x00606FC8, true},
    {0x00B1DC00, 0x00606FC8, true},
    {0x00B1DE00, 0x00606FC8, true},
    {0x00B1E000, 0x00606FC8, true},
    {0x00B1E240, 0x00606FC8, true},
    {0x00B1E480, 0x00606FC8, true},
    {0x00B1E680, 0x00608024, true},  // NPC that fights along
    {0x00B1E8C0, 0x00606FC8, true},
    {0x00B1EAA0, 0x00606FC8, true},
    {0x00B1ECE0, 0x00606FC8, true},
    {0x00B1EF20, 0x00606FC8, true},
    {0x00B1F160, 0x00606FC8, true},
    {0x00B1F3A0, 0x00606FC8, true},
    {0x00B1F5E0, 0x00606FC8, true},
    {0x00B1F820, 0x00606FC8, true},
    {0x00B1FA60, 0x00606FC8, true},
    {0x00B1FC40, 0x00606FC8, true},
    {0x00B1FE80, 0x00606FC8, true},
    {0x00B20080, 0x00606FC8, true},
    {0x00B20280, 0x00606FC8, true},
    {0x00B20480, 0x00606FC8, true},
    {0x00B206C0, 0x00606FC8, true},
    {0x00B20900, 0x00606FC8, true},
    {0x00B20B00, 0x00606FC8, true},
    {0x00B20D00, 0x00606FC8, true},
    {0x00B20F40, 0x00606FC8, true},
    {0x00B21180, 0x00606FC8, true},
    {0x00B213C0, 0x00606FC8, true},
    {0x00B215C0, 0x00606FC8, true},  // NPC Rappy
    {0x00B217A0, 0x00606FC8, true},
    {0x00B219E0, 0x00606FC8, true},
    {0x00B21C20, 0x00606FC8, true},
    {0x00B21E60, 0x00606FC8, true},
    {0x00B220A0, 0x00606FC8, true},
    {0x00B222E0, 0x00606FC8, true},
    {0x00B22520, 0x00606FC8, true},
    {0x00B22760, 0x00606FC8, true},
    {0x00B22960, 0x0060DDC8, true},  // NPC Hildebear
    {0x00B22BA0, 0x00606FC8, true},
    {0x00B22DA0, 0x00606FC8, true},
    {0x00B22FA0, 0x00606FC8, true},
    {0x00B231A0, 0x00606FC8, true},
    {0x00B233A0, 0x00606FC8, true},
    {0x00B23840, 0x00606FC8, true},
    {0x00B23A40, 0x00606FC8, true},
    {0x00B23C40, 0x00606FC8, true},
    {0x00B23E80, 0x00606FC8, true},
    {0x00B240C0, 0x00606FC8, true},
    {0x00B24300, 0x00606FC8, true},
    {0x00B24540, 0x00606FC8, true},
    {0x00B24780, 0x00606FC8, true},
    {0x00B267C0, 0x00618C90, true},  // Dubwitch
    // What comes off the enemies
    {0x00AFF71C, 0x00511F1C, true, LOOSE},  // what is left of one that bursts (Mothmant, Sinow, Canadine, Dubchic, Garanz)
    {0x00B001A0, 0x0051AC78, true, LOOSE},  // Monest, what leaps out as it comes down
    {0x00B00498, 0x0051F2A0, true, LOOSE, 3.0f},  // Grass Assassin, the insects that run out of it
    {0x00B02500, 0x00539E5C, true, LOOSE},  // Dark Belra, the arm it throws
    {0x00B04978, 0x00557808, true, LOOSE},  // Dubchic, a piece knocked off it
    {0x00B06130, 0x00570718, true, LOOSE},  // Garanz, the missile that runs along the floor
    {0x00B061B0, 0x00570E7C, true, LOOSE},  // Garanz, the missiles that fly
    {0x00B2F2C8, 0x00410894, true, LOOSE},  // fragments (the armour of a Garanz, broken boxes)
    // The Dragon
    {0x00AF3A20, 0x004245B0, true, BODY, 0.0f, 600.0f},  // Dragon, Sil Dragon
    {0x00AF41B0, 0x004294D8, true, LOOSE, 12.0f},  // the rocks it throws up
    // De Rol Le
    {0x00AF4298, 0x00429BC0, true, LOOSE},  // pieces of a broken joint
    {0x00AF42A8, 0x0042A034, true, LOOSE},  // pieces of the broken skull
    {0x00AF4440, 0x004335BC, true, BODY, 0.0f, 600.0f},  // De Rol Le, Dal Ra Lie: the body
    {0x00AF4650, 0x00434D34, true, LOOSE},  // the chain that hangs from it
    {0x00AF46E0, 0x0061CDB0, true},  // the ten joints of its shell, for the target marker
    {0x00AF4A00, 0x0043618C, true},  // its mines (base class)
    {0x00AF4BE0, 0x0043618C, true},  // its mines, five
    {0x00AF4DC0, 0x0043618C, true},  // its mines, three
    {0x00AF50E8, 0x00439024, true, LOOSE},  // its tentacles
    {0x00AF5170, 0x0043A190, true},  // rocks from the ceiling
    // Vol Opt
    {0x00AF57A0, 0x0043EF3C, true, BODY, 0.0f, 600.0f},  // the core
    {0x00AF5A60, 0x00440B98, true, BODY, 0.0f, 600.0f},  // the pillar
    {0x00AF5EE0, 0x00442484, true, BODY, 0.0f, 600.0f},  // the face in the screens
    {0x00AF6220, 0x00444220, true, BODY, 0.0f, 600.0f},  // the second form
    {0x00AF6560, 0x0044A29C, true},  // the cage
    {0x00AF6790, 0x0044AFC8, true},  // missiles
    {0x00AF6870, 0x0044B698, true},  // the press
    {0x00AF68C8, 0x0044B9A0, true, LOOSE},  // the hatches of the screens and of the second form
    // Dark Falz
    {0x00AF6BD8, 0x0044EB18, true, LOOSE},  // scene: the first form comes up
    {0x00AF6C60, 0x0044F188, true, LOOSE},  // scene: the first form turns into the second
    {0x00AF6CE8, 0x0044F984, true, LOOSE},  // scene: the second form falls
    {0x00AF6D70, 0x0044FE90, true, LOOSE},  // scene: its end where there is no third form
    {0x00AF6DF8, 0x004505B8, true, LOOSE},  // scene: the second form turns into the third
    {0x00AF6E80, 0x00450D94, true, LOOSE},  // scene: the third form dies
    {0x00AF6F08, 0x00451334, true, LOOSE},  // scene: before the fight, far outside the arena
    {0x00AF7508, 0x00453EC4, true, LOOSE},  // the figure at the entrance that fades
    {0x00AF75A0, 0x00454EF0, true, BODY, 0.0f, 600.0f},  // first form
    {0x00AF77E0, 0x00458010, true, BODY, 0.0f, 600.0f},  // second form
    {0x00AF7A60, 0x0045BD3C, true, BODY, 60.0f, 600.0f},  // third form
    {0x00AF7D60, 0x0061CDB0, true},  // Darvants, for the target marker
    {0x00AF7EC0, 0x0061CDB0, true},  // the same
    {0x00AF8020, 0x0061CDB0, true},  // the same
    {0x00AF81D0, 0x00461174, true, SWARM, 5.0f},  // all the Darvants
};
constexpr size_t CLASS_COUNT = sizeof(CLASSES) / sizeof(CLASSES[0]);

}  // namespace smoothbodies
