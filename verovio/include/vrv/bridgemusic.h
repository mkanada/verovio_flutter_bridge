/////////////////////////////////////////////////////////////////////////////
// Name:        bridgemusic.h
// Author:      Verovio Team
// Created:     2026
// Copyright (c) Authors and others. All rights reserved.
/////////////////////////////////////////////////////////////////////////////

#ifndef __VRV_BRIDGE_MUSIC_H__
#define __VRV_BRIDGE_MUSIC_H__

#include <optional>
#include <string>
#include <vector>

namespace vrv {

class Doc;

//----------------------------------------------------------------------------
// BridgeMusic
//----------------------------------------------------------------------------

// Null convention: an empty string means null for the nullable text fields (left, right, ending,
// chord, grace = "" is false, sym, mode, name, text, sig), and a zero count or zero bpm means null.

// One part (§2.9, rule 5): a <part> of a MusicXML source, or a staffGrp of an MEI one.
struct BridgeMusicPart {
    std::string id;
    std::string name; // "" = null
    std::vector<int> staves;
};

struct BridgeMusicTuplet {
    int num = 0; // 0 = no tuplet
    int numbase = 0;
};

// One note, rest, multi-measure rest or space of a layer (docs/formato/especificacao-v1.md §2.9, rule 4).
struct BridgeMusicEvent {
    std::string id;
    std::string t; // "n", "r", "mr" or "s"
    std::string chord; // "" = null
    std::string grace; // "" = false, "acc" or "unacc"
    BridgeMusicTuplet tuplet;
};

struct BridgeMusicLayer {
    int n = 0;
    std::vector<BridgeMusicEvent> events;
};

struct BridgeMusicStaff {
    int n = 0;
    std::vector<BridgeMusicLayer> layers;
};

struct BridgeMusicMeter {
    int count = 0;
    int unit = 0;
    std::string sym; // "" = null, "common" or "cut"
};

struct BridgeMusicKey {
    std::string sig; // "" = null (no standard name)
    int fifths = 0;
    std::string mode; // "" = null
};

struct BridgeMusicMeasure {
    std::string id;
    int index = 0;
    std::string n;
    std::string left; // "" = null
    std::string right; // "" = null
    std::string ending; // "" = null, else the @n of the enclosing <ending>
    BridgeMusicMeter meter;
    BridgeMusicKey key;
    std::vector<BridgeMusicStaff> staves;
};

// One trill, mordent or turn (§2.9, rule 6). A control has @startid, @tstamp or both: the one it lacks is null.
struct BridgeMusicOrnament {
    std::string id;
    std::string kind; // "trill", "mordent" or "turn"
    int measure = 0; // index of the measure
    std::string startid; // without the '#'; "" = null
    double tstamp = 0.0; // 0 = null
    std::string form; // "upper" or "lower" (mordent and turn); "" = null
    bool delayed = false; // turn played after its note
    std::optional<int> accidUpper; // written alteration (semitones) of the note above
    std::optional<int> accidLower; // the same, for the note below
};

struct BridgeMusicTempo {
    std::string id;
    int measure = 0; // index of the measure that holds the tempo
    double bpm = 0.0; // 0 = null
    std::string text; // "" = null
};

struct BridgeMusicDegree {
    int value = 0;
    int alter = 0;
    std::string type; // "add", "alter" or "subtract"
};

// One <harmony> (§2.9, rule 7). The structured fields come from the MusicXML (HarmData); a MEI source has
// none of them, so they stay empty and `text` is the only one set. rootAlter is null when root is; bassAlter
// is null when bass is. With a transposition, root and bass are the transposed ones, spelled as `text` is;
// kind, degrees and the numeral are not transposed.
struct BridgeMusicHarmony {
    std::string id;
    int measure = 0; // index of the measure
    int staff = 1;
    double tstamp = 1.0;
    std::string root; // "" = null (a numeral has no root)
    int rootAlter = 0;
    std::string kind; // "" = null
    std::string kindText; // "" = null
    std::string bass; // "" = null
    int bassAlter = 0;
    std::vector<BridgeMusicDegree> degrees;
    std::string numeralRoot; // "" = no numeral
    int numeralAlter = 0;
    std::string text; // what the Verovio draws; never empty
};

// One <direction> with words (§2.9, rule 8). `place` is "above", "below" or "" (null).
struct BridgeMusicDirection {
    std::string id;
    int measure = 0; // index of the measure
    int staff = 1;
    double tstamp = 1.0;
    std::string place;
    std::string text; // the words, joined in document order; never empty
};

// The expression marks written on the score (§2.9, rule 11; G10). Every id is a note id (a chord is expanded
// to its notes, or stands as its first note where one note is wanted).
struct BridgeMusicDynamic {
    std::string id;
    int measure = 0; // index of the measure
    int staff = 1;
    std::string startid; // the first note at or after the mark; "" = null
    std::string level; // as written: "p", "mf", "sfz"...; never empty
};

struct BridgeMusicHairpin {
    std::string id;
    int staff = 1;
    std::string form; // "cres" or "dim"
    std::string startid; // first note under it
    std::string endid; // last note under it
};

struct BridgeMusicSlur {
    std::string id;
    std::string startid;
    std::string endid;
};

struct BridgeMusicFingering {
    std::string id; // the note
    std::string text; // as written; never empty
};

// The notated musical structure of a document (docs/formato/especificacao-v1.md §2.9, music.json).
struct BridgeMusic {
    std::vector<BridgeMusicPart> parts;
    std::vector<BridgeMusicMeasure> measures;
    std::vector<BridgeMusicOrnament> ornaments;
    std::vector<BridgeMusicHarmony> harmonies;
    std::vector<BridgeMusicDirection> directions;
    std::vector<BridgeMusicTempo> tempi;
    std::vector<BridgeMusicDynamic> dynamics;
    std::vector<BridgeMusicHairpin> hairpins;
    std::vector<BridgeMusicSlur> slurs;
    std::vector<std::string> staccato; // note ids
    std::vector<std::string> accents; // note ids
    std::vector<std::string> arpeggios; // note ids
    std::vector<BridgeMusicFingering> fingerings;

    // The caller omits music.json when there is no measure (same rule as the other documents).
    bool IsEmpty() const { return measures.empty(); }
};

/**
 * Reads the notated structure of `doc` (M03). Reads only; it never changes the Doc. It works on the
 * Doc as the render left it (cast-off pages included), so it must run before anything that Select()s
 * or re-lays-out the Doc (the alternates). Ids are the notated xml:ids; no "-rend<N>" suffix appears
 * because the notated Doc is never expanded here.
 */
BridgeMusic ReadBridgeMusic(Doc &doc);

} // namespace vrv

#endif // __VRV_BRIDGE_MUSIC_H__
