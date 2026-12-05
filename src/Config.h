#pragma once

namespace Config
{
	struct Slot
	{
		std::string id;    // "F1", "M3"
		std::string root;  // data-relative folder, e.g. "Sound\\fx\\IVDT\\F1"; may be
		                   // empty for slots defined purely by explicit categories
		char        sex;   // 'F' female, 'M' male, 'A' all/any (sex-neutral: creature
		                   // and sfx slots). 'A' matches either sex on explicit routes
		                   // (race_map / voicetype_map / overrides) but is excluded from
		                   // the blind default-by-sex fallback. For the category layer it
		                   // shares the MALE aliases/fallbacks (where presets author
		                   // creature/neutral fallbacks) but skips male_only_remap.

		// explicit [slot.categories]: normalized category -> data-relative files.
		// These bypass the filesystem scan, so they can reference BSA-packed audio
		// (the engine's resource loader resolves archives; directory scans cannot).
		std::unordered_map<std::string, std::vector<std::string>> categories;

		// folder-string [slot.categories] values: normalized category -> one
		// folder to scan ('Sound\...' = full Data-relative path, otherwise
		// relative to the slot's path). Scanned like the [sfx] table, so loose
		// files only - BSA-packed audio needs the file-list form above.
		std::unordered_map<std::string, std::string> categoryDirs;

		// normalized category -> the spelling the author actually wrote in the TOML,
		// for both maps above. Normalizing is one-way (it strips case and spacing),
		// but the voice log is a transcript pack authors grep against their own
		// folder/key names, so the authored spelling has to survive the scan.
		std::unordered_map<std::string, std::string> categoryNames;

		// optional slot consulted per-category when this slot resolves a
		// category to nothing - lets a scanned pack slot backfill from a stock
		// slot (chains allowed, capped at 4 hops)
		std::string fallbackSlot;  // normalized id; empty = none

		// optional muffled parallel slot used instead of this one when the
		// speaking actor is gagged (see [gag]). Same category names, gagged
		// audio. Empty = this slot has no gagged variant.
		std::string gagSlot;  // normalized id; empty = none

		// true = this slot is reached only by script (PlayVoiceFromSlot), never by
		// actor->slot routing, so the wiring audit must NOT flag it as an orphan
		// ("has audio but no route"). For deliberately manual pools (e.g. a mod's
		// own SFX/ambient slot it plays directly). Default false.
		bool scriptOnly{ false };

		// optional per-slot schema label, for consumers whose voice packs ship in
		// more than one folder/category layout. "B" = the partitioned compound-name
		// layout, "D" = the tagged layout, "A" (default) = the
		// primary one. AudioUtil does not interpret it — tag scoring engages on the
		// FACTS a call carries, not on this label; a consumer mod sets it and gates
		// its own category/fact emission on it. Empty/unset = "A".
		std::string variation;  // "A", "B" or "D"; default "A"

		// optional per-slot pool picking (docs/tags.md "Sharing the lines"). Unset (default)
		// = the ladder: the best pool leads and yields one line when its deck runs out, as
		// always. Set (> 0) = each line of the best pool is that many times as likely as
		// each line of ONE no-repeat bag over every lower qualifying pool that shares the
		// best pool's mixKeep tokens, so the best pool's share of draws is
		// w*n_best / (w*n_best + n_bag) and grows with its size; every request in the slot
		// (untagged and single-pool ones too) also gets spaced reshuffles. Opt-in per slot:
		// a pack that never sets it, and every other slot, keeps the ladder.
		std::optional<float> bestWeight;
		// with bestWeight: axis names or single tokens (normalized) a lower pool must share
		// with the best pool to join the bag, e.g. ["mood", "intensity", "climax",
		// "creature"]: a pool missing one the best pool has stays out. Mixing is the
		// author's explicit choice: unset = no mixing (bestWeight is warned and the
		// ladder kept), [] = every qualifying pool joins, on purpose.
		std::optional<std::vector<std::string>> mixKeep;
	};

	// a plugin + local form id reference, resolved to a live form at load
	// (e.g. "Devious Devices - Assets.esm|7EB8"). Used for the [gag] and [tongue]
	// markers: both worn keywords and specific worn item forms.
	struct FormRef
	{
		std::string   plugin;
		std::uint32_t localID{ 0 };
	};

	using StringMap = std::unordered_map<std::string, std::string>;
	using SlotList = std::vector<std::string>;  // candidate slot ids, picked per actor

	// one tag axis: a named group of mutually-exclusive tokens sharing a
	// weight. The whole vocabulary is config-defined ([tags], additive across
	// base + overlays) — the DLL ships none, keeping the neutral default SFW
	// and game-agnostic.
	struct TagAxis
	{
		std::string              name;    // normalized ("mood", "beastkind", ...)
		std::vector<std::string> tokens;  // normalized token list (replaces the axis's)
		int                      weight{ 1 };
	};

	struct Settings
	{
		std::vector<Slot> slots;

		std::string defaultFemaleSlot{ "F1" };
		std::string defaultMaleSlot{ "M1" };

		// Third default, for a CREATURE (an actor whose race carries no ActorTypeNPC
		// keyword) that no explicit route claims — no [npc_overrides] pin, no
		// [voicetype_map] entry, no [race_map] hint. Creatures NEVER reach the by-sex
		// default/scan below it: every slot that scan can pick is an 'F'/'M' human
		// voice pack, so an unmapped frostbite spider would speak human lines.
		// Empty (the default) = such a creature resolves to nothing and stays silent
		// (GetSlotForActor returns "", so a script can test before playing); name a
		// generic creature slot here to give them all one. Explicit routing is
		// unaffected — a race_map'd creature slot, a pin or a voicetype route all
		// still win, and PlayVoiceFromSlot never comes here at all.
		std::string defaultCreatureSlot;

		// slots reserved for the player: the PC resolves to these first, and other
		// actors never resolve to them. Empty = no reservation for that sex.
		std::string pcFemaleSlot;
		std::string pcMaleSlot;

		// voicetype resolution (keys normalized). Map values may list several
		// candidate slots ("MaleBandit" -> ["M3", "M4"]); the resolver spreads
		// actors across them deterministically by form id.
		bool      voicetypeRemapEnabled{ true };
		StringMap voicetypeRemap;  // "maleguard" -> "malenord" (values are voicetype names)
		std::unordered_map<std::string, SlotList> voicetypeMap;  // "malenord" -> slot ids
		StringMap npcOverrides;    // "plugin.esp|formid-lowercase-hex" -> slot id

		// race fallback when no voicetype maps: normalized race hints matched as
		// substrings of the actor's race editor id ("nord" matches NordRaceVampire).
		// Sorted longest-hint-first at load so the most specific entry wins.
		std::vector<std::pair<std::string, SlotList>> raceMap;  // hint -> slot ids

		// category layer (keys normalized; values are raw folder/category names)
		StringMap femaleAliases;
		StringMap maleAliases;
		StringMap maleOnlyRemap;  // female-engine category -> male category
		StringMap femaleFallbacks;
		StringMap maleFallbacks;

		StringMap sfxTable;  // normalized name -> data-relative folder

		std::unordered_map<std::string, float> groupVolumes;

		// PlaySFX (and the voice-category last resort) resolves a name first as a
		// category of this slot, then as an entry of the flat [sfx] table. Routing
		// sfx through a normal [[slot]] lets sfx pools use the full slot toolset:
		// explicit file lists (BSA-capable), folder refs, or a scanned path — none
		// of which the string-only [sfx] table can express. Empty = [sfx] only.
		std::string sfxSlot{ "SFX0" };

		std::uint32_t soundFlags{ 0x1A };
		std::uint32_t soundPriority{ 128 };

		// Pack-author playback transcript (see VoiceLog): "off" (default),
		// "player" (the PC's lines only) or "all". Writes a second log file,
		// <SKSE logs>\AudioUtil_Voices.log, one line per voice line: the category
		// a consumer asked for, its facts, where resolution landed and the exact
		// file that played. Kept as the raw string so Config stays free of the
		// VoiceLog header (Tags -> Config would be a cycle); VoiceLog parses it.
		// Base-only global; runtime override: `autest voicelog`.
		std::string voiceLog{ "off" };

		// Whether IsGamePaused() reports a FROZEN WORLD (RE::Main::freezeTime) in
		// addition to a real menu-mode pause. That flag is what the ImGui overlay
		// menus set (SKSE Menu Framework's GameLock) - they never enter menu mode,
		// so the Papyrus VM runs straight through them and a consumer's voice
		// scheduler keeps advancing lines over a frozen scene unless it can see
		// this. The same flag is set by the console's `tfc 1` (free camera WITH
		// time frozen - plain `tfc` does not set it), so turning this off is the
		// escape hatch for anyone who wants voices to keep going while a scene is
		// frozen for screenshots. Off = IsGamePaused() reports only menu-mode
		// pauses. Base-only global.
		bool pauseOnFreezeTime{ true };

		// 3D-position voices at the speaker (distance attenuation) vs play them
		// flat/2D at full volume. Off makes every speaker equally audible - the
		// player's voice is otherwise at the listener while partners attenuate
		// with distance. Lipsync is unaffected (it uses the mouth actor, not 3D).
		bool voice3D{ true };

		// when a PlayVoice call names a channel that is still playing a line,
		// skip the new line instead of cutting the old one off. Makes a speaker
		// finish their line before the next starts (per-channel, so different
		// speakers still overlap). SFX and PlayFile/PlayFolder are unaffected.
		bool voiceNoInterrupt{ false };

		// Distance attenuation for follow-positioned sounds (voice + sfx). Loose-file
		// playback has no sound-descriptor rolloff curve, so a followed sound barely
		// gets quieter with distance. When enabled, the
		// per-instance volume is scaled by the listener->speaker distance: full within
		// attenuationNear, then an inverse-distance rolloff (-6 dB per doubling)
		// renormalized to reach attenuationFloor at attenuationFar (units, ~70/m).
		// Re-sampled every 250 ms while a line plays, so movement tracks (see the
		// InstanceManager ticker). Off by default = no change for existing consumers.
		// Only meaningful when a sound plays far from the player (e.g. NPC-only scenes).
		// Not applied to a sound the engine already rolls off (dialogueOutputModel).
		bool  voiceAttenuation{ false };
		float attenuationNear{ 200.0f };
		float attenuationFar{ 1800.0f };
		float attenuationFloor{ 0.05f };

		// A sound that follows an NPC plays through the game's own "Dialogue
		// Output Model 3D" default object, the model a real NPC line uses: placed
		// in the speakers and rolled off with distance by the engine. Built from a
		// bare file, it otherwise played centered and at full level wherever it
		// followed. The player's own lines are left as they were. Base-only
		// global; runtime override: `autest outmodel`.
		bool dialogueOutputModel{ true };

		// Voice lines (the PlayVoice family and the *WithLipSync variants) are
		// scaled by the game's Voice volume, the way real dialogue is, so they
		// stay level with it. Base-only global; runtime override: `autest voiceslider`.
		bool voiceSlider{ true };

		bool          ppaEnabled{ true };
		std::uint32_t ppaEventRateMs{ 2000 };

		// amplitude-envelope lipsync for PlayVoice/PlayVoiceFromSlot
		bool          lipsyncEnabled{ true };
		float         lipsyncGain{ 1.0f };
		std::uint32_t lipsyncAttackMs{ 30 };
		std::uint32_t lipsyncReleaseMs{ 90 };
		float         lipsyncMinLevel{ 0.04f };
		// when the speaker is in a dialogue with the player, the game's own
		// dialogue/voice system drives their mouth from the real voice file, so
		// AudioUtil stays off it (default true). Checked at Start and re-checked
		// mid-line, like the gag guard.
		bool          lipsyncBlockInDialogue{ true };
		// real phoneme lipsync from .lip data (same-stem .lip / fuz-embedded):
		// when a played line has one, its authored curves drive the mouth
		// instead of the amplitude envelope (runtime toggle: autest lipfiles)
		bool          lipsyncUseLipFiles{ true };
		// interpolation strength between the 30 fps lip frames when sampling,
		// 0..1: 0 = hold each frame (stepped), 1 = full lerp (smooth),
		// between = partial — applies to lip + pseudo playback
		float         lipsyncFrameInterp{ 0.3f };  // default: lightly-softened steps
		// also drive the 17 MFG modifier channels (blinks/brows/gaze/head) a .lip
		// carries — ON by default; off hands the upper face to expression mods
		bool          lipsyncDriveModifiers{ true };
		// lines WITHOUT lip data: synthesize pseudo-phoneme curves from the
		// amplitude envelope (per-syllable vowel variety + lip closures after
		// silence gaps) instead of the plain Aah jaw-flap (runtime toggle:
		// autest pseudolip). Deterministic per file path.
		bool          lipsyncPseudoPhonemes{ false };
		// mouth timing lead in ms, all lipsync modes: positive samples the
		// curves ahead of the playback clock, compensating the engine's
		// start-detection + mix-ahead latency when the mouth visibly trails
		// the sound. Calibrate live: autest liplead <ms>
		std::int32_t  lipsyncLeadMs{ 0 };
		// pseudo-synthesis tuning (SynthesizePseudoLip). Calibrate visually in
		// tools/lipsim ("copy constants"), paste here, `au reload` — no rebuild.
		float         lipsyncPseudoVoicedFloor{ 0.05f };  // voiced when envelope >= max(min_level, this)
		float         lipsyncPseudoValleyRatio{ 0.6f };   // split syllables at valleys below this * running peak
		std::uint32_t lipsyncPseudoMinSylFrames{ 3 };     // minimum syllable length (30 fps frames)
		std::uint32_t lipsyncPseudoGapFrames{ 5 };        // silence frames (30 fps) that earn a BMP lip closure
		float         lipsyncPseudoClosure{ 0.85f };      // closure peak weight (lead-in frame = 0.65x this)
		float         lipsyncPseudoSpeechiness{ 0.30f };  // 0 = open-mouth moan vowels, 1 = full speech phoneme palette (corpus-weighted)
		float         lipsyncLipJawBoost{ 0.5f };        // lip mode: drive Aah with this fraction of the frame's strongest channel (0 = authored curves verbatim)
		bool          lipsyncDriveShown{ true };          // write the SHOWN mouth too, so the face update's slide (one speed per actor) can't rate-limit speech
		std::uint32_t lipsyncShownEaseMs{ 250 };          // drive_shown: ease from the face's mouth into the line over this long
		float         lipsyncPseudoJawBase{ 1.0f };       // continuous Aah under-layer: fraction of the envelope that always drives the jaw beneath the vowel picks
		// requested categories that never drive lipsync — the line plays mouth-still.
		// For pools that aren't vocalization (oral sfx: slurping) or where another
		// system owns the mouth (a climax/ahegao face). Matched on the REQUESTED
		// category name (normalized), before aliasing/remap.
		std::unordered_set<std::string> lipsyncBlockCategories;
		// note: a gagged actor's lipsync is suppressed via [gag] device detection
		// (see GagState), not an MFG mouth-open threshold.

		// gagged-voice routing: when a speaking actor wears any gag marker — a
		// worn keyword from gagKeywords or a specific worn item from gagItems —
		// a slot's voice resolves from its gag_slot instead. If the gag slot
		// lacks the requested category, gagDefaultCategory (a muffled catch-all)
		// plays there rather than leaking the clear line. Dormant with no
		// markers configured, so the SFW-neutral default is unaffected.
		bool                  gagEnabled{ true };
		std::string           gagDefaultCategory;  // normalized; empty = none
		std::vector<FormRef>  gagKeywords;
		std::vector<FormRef>  gagItems;  // specific worn item forms (ARMO/…)

		// on-screen captions: when a played wav has a same-named .toml sidecar
		// next to it (line01.wav + line01.toml) holding per-language text
		// (en = "...", ru = "..."), the resolved text is shown as a game
		// subtitle attributed to the speaker while the line plays, and an
		// "AudioUtil_Caption" mod event is sent (see CaptionManager). Loose
		// files only — a sidecar can't be read out of a BSA.
		bool        captionsEnabled{ true };
		// sidecar key to read: "auto" resolves the game's sLanguage ini setting
		// to a two-letter code ("ENGLISH" -> "en"); any other value is used
		// verbatim (lowercased), so a pack may invent its own keys
		std::string captionsLanguage{ "auto" };
		// false = don't inject the HUD subtitle, only send the mod event — for
		// a consumer that draws captions with its own UI
		bool        captionsHud{ true };

		// worn-tongue lipsync suppression: when a speaking actor wears any tongue
		// marker — a worn keyword from tongueKeywords or a specific worn item form
		// from tongueItems — lipsync is suppressed for that line (a visible tongue
		// needs the mouth held open; a lipsync jaw-flap would clip it). Detection
		// only, no voice rerouting. Dormant with no markers, so the SFW-neutral
		// default is unaffected. Mirrors the [gag] marker lists (see TongueState).
		bool                  tongueEnabled{ true };
		std::vector<FormRef>  tongueKeywords;
		std::vector<FormRef>  tongueItems;  // specific worn tongue-armor forms (ARMO)

		// the merged [tags] vocabulary (ADDITIVE across base + overlays, like
		// slots: same-named axes union their tokens, weight last-writer-wins) —
		// so several consumer mods can each ship their own axes and coexist.
		// Empty (the SFW-neutral default) = the entire tag layer is dormant and
		// category scans behave exactly pre-tags.
		std::vector<TagAxis> tagAxes;
	};

	// lowercase + strip non-alphanumerics: "About To Cum" == "AboutToCum" == "abouttocum"
	std::string Normalize(std::string_view a_text);

	// canonical npc-override lookup key (same form as [npc_overrides] keys after parsing)
	std::string MakeNpcKey(std::string_view a_plugin, std::uint32_t a_localID);

	// parse Data\SKSE\Plugins\AudioUtil\AudioUtil.toml.
	// On error the previous (or default) settings are kept and the error is logged.
	bool Load();

	std::shared_ptr<const Settings> Get();

	const Slot* FindSlot(const Settings& a_settings, std::string_view a_id);
}
