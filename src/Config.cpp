#include "Config.h"

#include "VoiceLog.h"

#include <toml++/toml.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <vector>

namespace Config
{
	namespace
	{
		// Base config, then overlay files. The base loads first (holds the SFW
		// defaults + machine-wide tuning); each config\*.toml then merges on top in
		// sorted filename order, so consumer mods ship their own file instead of
		// clobbering a single shared one. Numeric prefixes (50_, 99_) let a mod
		// deliberately win the global scalars. See MergeFile for merge semantics.
		constexpr auto CONFIG_DIR = "Data\\SKSE\\Plugins\\AudioUtil"sv;
		constexpr auto BASE_FILE = "AudioUtil.toml"sv;
		constexpr auto OVERLAY_SUBDIR = "config"sv;

		std::shared_ptr<const Settings> g_settings = std::make_shared<Settings>();
		std::mutex                      g_settingsLock;
		std::mutex                      g_loadLock;

		void StoreSettings(std::shared_ptr<const Settings> a_settings)
		{
			std::scoped_lock lock{ g_settingsLock };
			g_settings = std::move(a_settings);
		}

		// canonical npc-override key: normalized plugin name + "|" + lowercase hex local id
		// without leading zeros. "MyFollower.esp|000D62" -> "myfolloweresp|d62"
		std::optional<std::string> CanonicalFormKey(std::string_view a_plugin, std::uint32_t a_localID)
		{
			if (a_plugin.empty() || a_localID == 0) {
				return std::nullopt;
			}
			return MakeNpcKey(a_plugin, a_localID);
		}

		std::optional<std::string> ParseFormKey(std::string_view a_key)
		{
			const auto sep = a_key.find('|');
			if (sep == std::string_view::npos) {
				return std::nullopt;
			}
			auto idText = a_key.substr(sep + 1);
			if (idText.starts_with("0x") || idText.starts_with("0X")) {
				idText.remove_prefix(2);
			}
			std::uint32_t localID = 0;
			const auto [ptr, ec] = std::from_chars(idText.data(), idText.data() + idText.size(), localID, 16);
			if (ec != std::errc{} || ptr != idText.data() + idText.size()) {
				return std::nullopt;
			}
			return CanonicalFormKey(a_key.substr(0, sep), localID);
		}

		void ReadStringMap(const toml::table* a_table, StringMap& a_out, bool a_normalizeValues)
		{
			if (!a_table) {
				return;
			}
			for (auto&& [key, value] : *a_table) {
				if (const auto str = value.value<std::string>()) {
					a_out[Normalize(key.str())] = a_normalizeValues ? Normalize(*str) : *str;
				}
			}
		}

		// a map value that is either a single slot id or an array of candidates
		SlotList ReadSlotList(const toml::node& a_value)
		{
			SlotList out;
			if (const auto single = a_value.value<std::string>()) {
				out.push_back(*single);
			} else if (const auto* arr = a_value.as_array()) {
				for (const auto& entry : *arr) {
					if (const auto item = entry.value<std::string>()) {
						out.push_back(*item);
					}
				}
			}
			return out;
		}

		// parse a "Plugin.esp|FormID" string array into FormRefs. Shared by the
		// [gag] and [tongue] marker lists (each has a keywords + items array).
		// a_section names the toml section for the warning messages.
		void ParseFormRefs(const toml::array* a_arr, const char* a_section, const char* a_what,
						   std::vector<FormRef>& a_out)
		{
			if (!a_arr) {
				return;
			}
			for (const auto& entry : *a_arr) {
				const auto text = entry.value<std::string>();
				if (!text) {
					continue;
				}
				// "Plugin.esp|7EB8" -> {plugin, localID}; the id is hex, 0x optional
				const auto sep = text->find('|');
				if (sep == std::string::npos) {
					logger::warn("[{}] {} '{}' missing '|' — expected 'Plugin.esp|FormID'", a_section, a_what, *text);
					continue;
				}
				std::string_view idText = std::string_view(*text).substr(sep + 1);
				if (idText.starts_with("0x") || idText.starts_with("0X")) {
					idText.remove_prefix(2);
				}
				FormRef ref;
				ref.plugin = text->substr(0, sep);
				const auto [ptr, ec] =
					std::from_chars(idText.data(), idText.data() + idText.size(), ref.localID, 16);
				if (ref.plugin.empty() || ec != std::errc{} || ptr != idText.data() + idText.size()) {
					logger::warn("[{}] {} '{}' has an invalid form id", a_section, a_what, *text);
					continue;
				}
				a_out.push_back(std::move(ref));
			}
		}
	}

	std::string MakeNpcKey(std::string_view a_plugin, std::uint32_t a_localID)
	{
		return std::format("{}|{:x}", Normalize(a_plugin), a_localID);
	}

	std::string Normalize(std::string_view a_text)
	{
		std::string out;
		out.reserve(a_text.size());
		for (const unsigned char ch : a_text) {
			if (std::isalnum(ch)) {
				out.push_back(static_cast<char>(std::tolower(ch)));
			}
		}
		return out;
	}

	// Merge one parsed TOML file into an accumulating Settings. Called once per
	// config file in load order (base first, then config\*.toml sorted), so the
	// merge rules are:
	//   - scalar globals ([general]/[ppa]/[lipsync]/[gag]/[captions] toggles) are
	//     last-writer-wins: value_or(settings->x) carries the prior file's value
	//     forward, and a later file only overrides keys it actually specifies.
	//   - maps ([npc_overrides], [voicetype_map], [sfx], aliases, ...) union,
	//     last-writer-wins per key.
	//   - [[slot]] is keyed by id: a later file with the same id replaces the
	//     whole slot (no per-category deep merge) and logs a warning.
	//   - [gag].keywords, [gag].items, [tongue].keywords, [tongue].items and
	//     [race_map] accumulate; race_map is sorted once by Load after all files merge.
	// Global scalar sections ([general], [ppa], [lipsync], [captions], and the
	// [gag]/[tongue]/[voicetype_remap] enable toggles) are OWNED BY THE BASE AudioUtil.toml only. A config\*.toml
	// overlay that sets them is ignored with a warning — this keeps a content mod
	// (or the user's own tuning) from silently stomping engine-wide globals.
	// Overlays remain free to contribute all the ADDITIVE data below (slots, sfx,
	// resolution/category maps, and the [gag]/[tongue] keywords/items).
	void MergeFile(Settings* settings, const toml::table& root, bool a_isBase)
	{
		// best_weight / mix_keep are per [[slot]]; anywhere else TOML parses them fine and
		// nothing reads them, so say so (a pack once set them under [lipsync], silently)
		for (auto&& [name, node] : root) {
			const auto* table = node.as_table();
			for (const char* key : { "best_weight", "mix_keep" }) {
				if (table ? table->contains(key) : name.str() == key) {
					logger::warn("{}{}{}: {} is a [[slot]] setting - ignored here", table ? "[" : "", name.str(),
						table ? "]" : "", key);
				}
			}
		}
		if (const auto* general = root["general"].as_table()) {
			if (!a_isBase) {
				logger::warn("[general] in an overlay is ignored — globals come only from the base AudioUtil.toml");
			} else {
				settings->sfxSlot = (*general)["sfx_slot"].value_or(settings->sfxSlot);
				settings->soundFlags = (*general)["sound_flags"].value_or(settings->soundFlags);
				settings->soundPriority = (*general)["sound_priority"].value_or(settings->soundPriority);
				settings->defaultFemaleSlot = (*general)["default_female_slot"].value_or(settings->defaultFemaleSlot);
				settings->defaultMaleSlot = (*general)["default_male_slot"].value_or(settings->defaultMaleSlot);
				settings->defaultCreatureSlot =
					(*general)["default_creature_slot"].value_or(settings->defaultCreatureSlot);
				settings->pcFemaleSlot = (*general)["pc_female_slot"].value_or(settings->pcFemaleSlot);
				settings->pcMaleSlot = (*general)["pc_male_slot"].value_or(settings->pcMaleSlot);
				settings->voice3D = (*general)["voice_3d"].value_or(settings->voice3D);
				settings->voiceNoInterrupt = (*general)["voice_no_interrupt"].value_or(settings->voiceNoInterrupt);
				settings->voiceAttenuation = (*general)["voice_attenuation"].value_or(settings->voiceAttenuation);
				settings->attenuationNear = (*general)["attenuation_near"].value_or(settings->attenuationNear);
				settings->attenuationFar = (*general)["attenuation_far"].value_or(settings->attenuationFar);
				settings->attenuationFloor = (*general)["attenuation_floor"].value_or(settings->attenuationFloor);
				settings->dialogueOutputModel =
					(*general)["dialogue_output_model"].value_or(settings->dialogueOutputModel);
				settings->voiceSlider = (*general)["voice_slider"].value_or(settings->voiceSlider);
				// the fuz cache's keys, retired in 1.0.0 (the engine plays a .fuz by
				// path itself): accepted and ignored, named once per launch (not per
				// reload: a preset mod's shipped toml may carry them for a while)
				static std::atomic<bool> retiredNoted{ false };
				std::string              retired;
				for (const char* key : { "fuz_cache_max_mb", "prewarm_fuz", "fuz_slots" }) {
					if (general->contains(key)) {
						retired += retired.empty() ? key : std::format(", {}", key);
					}
				}
				if (!retired.empty() && !retiredNoted.exchange(true)) {
					logger::info("[general] {}: retired in 1.0.0 (a .fuz plays by path, nothing is cached), ignored",
						retired);
				}
				settings->pauseOnFreezeTime =
					(*general)["pause_on_freeze_time"].value_or(settings->pauseOnFreezeTime);

				// validated here (not in VoiceLog) so a typo is reported next to the
				// rest of the config errors rather than silently logging nothing
				if (const auto mode = (*general)["voice_log"].value<std::string>()) {
					if (VoiceLog::ParseMode(*mode)) {
						settings->voiceLog = *mode;
					} else {
						logger::warn("[general] voice_log '{}' is not off/player/all — keeping '{}'",
							*mode, settings->voiceLog);
					}
				} else if (const auto on = (*general)["voice_log"].value<bool>()) {
					settings->voiceLog = *on ? "all" : "off";
				}

				if (const auto level = (*general)["log_level"].value<std::string>()) {
					const auto lvl = spdlog::level::from_str(*level);
					spdlog::default_logger()->set_level(lvl);
					spdlog::flush_on(lvl);
				}
			}
		}

		if (const auto* ppa = root["ppa"].as_table()) {
			if (!a_isBase) {
				logger::warn("[ppa] in an overlay is ignored — globals come only from the base AudioUtil.toml");
			} else {
				settings->ppaEnabled = (*ppa)["enable"].value_or(settings->ppaEnabled);
				settings->ppaEventRateMs = (*ppa)["event_rate_ms"].value_or(settings->ppaEventRateMs);
			}
		}

		if (const auto* lipsync = root["lipsync"].as_table()) {
			// block_categories is additive (any file may add mouth-still category
			// names for the pools it ships), but the scalar tuning is base-only
			// like the rest of the globals.
			if (a_isBase) {
				settings->lipsyncEnabled = (*lipsync)["enable"].value_or(settings->lipsyncEnabled);
				settings->lipsyncGain = (*lipsync)["gain"].value_or(settings->lipsyncGain);
				settings->lipsyncAttackMs = (*lipsync)["attack_ms"].value_or(settings->lipsyncAttackMs);
				settings->lipsyncReleaseMs = (*lipsync)["release_ms"].value_or(settings->lipsyncReleaseMs);
				settings->lipsyncMinLevel = (*lipsync)["min_level"].value_or(settings->lipsyncMinLevel);
				settings->lipsyncBlockInDialogue = (*lipsync)["block_in_dialogue"].value_or(settings->lipsyncBlockInDialogue);
				settings->lipsyncUseLipFiles = (*lipsync)["use_lip_files"].value_or(settings->lipsyncUseLipFiles);
				settings->lipsyncFrameInterp = std::clamp(
					(*lipsync)["frame_interpolation"].value_or(settings->lipsyncFrameInterp), 0.0f, 1.0f);
				settings->lipsyncDriveModifiers = (*lipsync)["drive_modifiers"].value_or(settings->lipsyncDriveModifiers);
				settings->lipsyncPseudoPhonemes = (*lipsync)["pseudo_phonemes"].value_or(settings->lipsyncPseudoPhonemes);
				settings->lipsyncLeadMs = std::clamp(
					(*lipsync)["lead_ms"].value_or(settings->lipsyncLeadMs), -300, 300);
				settings->lipsyncPseudoVoicedFloor = std::clamp(
					(*lipsync)["pseudo_voiced_floor"].value_or(settings->lipsyncPseudoVoicedFloor), 0.0f, 0.5f);
				settings->lipsyncPseudoValleyRatio = std::clamp(
					(*lipsync)["pseudo_valley_ratio"].value_or(settings->lipsyncPseudoValleyRatio), 0.1f, 0.95f);
				settings->lipsyncPseudoMinSylFrames = static_cast<std::uint32_t>(std::clamp(
					(*lipsync)["pseudo_min_syl_frames"].value_or(
						static_cast<std::int64_t>(settings->lipsyncPseudoMinSylFrames)),
					std::int64_t{ 1 }, std::int64_t{ 30 }));
				settings->lipsyncPseudoGapFrames = static_cast<std::uint32_t>(std::clamp(
					(*lipsync)["pseudo_gap_frames"].value_or(
						static_cast<std::int64_t>(settings->lipsyncPseudoGapFrames)),
					std::int64_t{ 1 }, std::int64_t{ 60 }));
				settings->lipsyncPseudoClosure = std::clamp(
					(*lipsync)["pseudo_closure"].value_or(settings->lipsyncPseudoClosure), 0.0f, 1.0f);
				settings->lipsyncPseudoSpeechiness = std::clamp(
					(*lipsync)["pseudo_speechiness"].value_or(settings->lipsyncPseudoSpeechiness), 0.0f, 1.0f);
				settings->lipsyncLipJawBoost = std::clamp(
					(*lipsync)["lip_jaw_boost"].value_or(settings->lipsyncLipJawBoost), 0.0f, 1.0f);
				settings->lipsyncDriveShown = (*lipsync)["drive_shown"].value_or(settings->lipsyncDriveShown);
				settings->lipsyncShownEaseMs = static_cast<std::uint32_t>(std::clamp(
					(*lipsync)["shown_ease_ms"].value_or(static_cast<std::int64_t>(settings->lipsyncShownEaseMs)),
					std::int64_t{ 0 }, std::int64_t{ 1000 }));
				settings->lipsyncPseudoJawBase = std::clamp(
					(*lipsync)["pseudo_jaw_base"].value_or(settings->lipsyncPseudoJawBase), 0.0f, 1.0f);
			} else if (lipsync->contains("enable") || lipsync->contains("gain") ||
					   lipsync->contains("attack_ms") || lipsync->contains("release_ms") ||
					   lipsync->contains("min_level") || lipsync->contains("block_in_dialogue") ||
					   lipsync->contains("use_lip_files") || lipsync->contains("frame_interpolation") ||
					   lipsync->contains("drive_modifiers") ||
					   lipsync->contains("pseudo_phonemes") || lipsync->contains("lead_ms") ||
					   lipsync->contains("pseudo_voiced_floor") || lipsync->contains("pseudo_valley_ratio") ||
					   lipsync->contains("pseudo_min_syl_frames") || lipsync->contains("pseudo_gap_frames") ||
					   lipsync->contains("pseudo_speechiness") || lipsync->contains("pseudo_jaw_base") || lipsync->contains("lip_jaw_boost") ||
					   lipsync->contains("drive_shown") || lipsync->contains("shown_ease_ms") ||
					   lipsync->contains("pseudo_closure")) {
				logger::warn("[lipsync] scalar settings in an overlay are ignored (base-only); block_categories still merge");
			}
			if (const auto* blocked = (*lipsync)["block_categories"].as_array()) {
				for (const auto& entry : *blocked) {
					if (const auto cat = entry.value<std::string>()) {
						settings->lipsyncBlockCategories.insert(Normalize(*cat));
					}
				}
			}
		}

		if (const auto* gag = root["gag"].as_table()) {
			// [gag].keywords/[gag].items are additive (any file may add gag markers),
			// but the enable/default_category scalars are base-only like the rest.
			if (a_isBase) {
				settings->gagEnabled = (*gag)["enable"].value_or(settings->gagEnabled);
				settings->gagDefaultCategory = Normalize((*gag)["default_category"].value_or(""s));
			} else if (gag->contains("enable") || gag->contains("default_category")) {
				logger::warn("[gag] enable/default_category in an overlay are ignored (base-only); its keywords/items still merge");
			}
			// both gag-marker lists share the "Plugin.esp|FormID" form: keywords
			// match by worn keyword, items match a specific worn item form. Parsed
			// by the shared ParseFormRefs (also used by [tongue] below).
			ParseFormRefs((*gag)["keywords"].as_array(), "gag", "keyword", settings->gagKeywords);
			ParseFormRefs((*gag)["items"].as_array(), "gag", "item", settings->gagItems);
		}

		if (const auto* tongue = root["tongue"].as_table()) {
			// like [gag]: enable is a base-only global, the keyword/item marker
			// lists are additive. Detection only — a worn tongue suppresses that
			// actor's lipsync (see TongueState/LipSync) — so there is no voice
			// rerouting and thus no default_category / gag_slot analogue.
			if (a_isBase) {
				settings->tongueEnabled = (*tongue)["enable"].value_or(settings->tongueEnabled);
			} else if (tongue->contains("enable")) {
				logger::warn("[tongue] enable in an overlay is ignored (base-only); its keywords/items still merge");
			}
			ParseFormRefs((*tongue)["keywords"].as_array(), "tongue", "keyword", settings->tongueKeywords);
			ParseFormRefs((*tongue)["items"].as_array(), "tongue", "item", settings->tongueItems);
		}

		if (const auto* tags = root["tags"].as_table()) {
			// The tag vocabulary (the DLL ships none — SFW-neutral default).
			// ADDITIVE across base + overlays, like slots/sfx: several consumer
			// mods can each ship their own axes and coexist on one install. A
			// same-named axis UNIONS its tokens (no file can remove another's —
			// so nothing already tagged ever turns into an unknown-token
			// exclusion); its weight is last-writer-wins (logged), the standard
			// additive convention — numeric filename prefixes order deliberately.
			// Cross-mod tokens are inert by construction: a token only matters
			// when the mod that defined it also sends it as a fact.
			// scores are summed weights and compared as "more specific wins"; a
			// negative weight would make a tagged pool score below the untagged
			// floor, i.e. rank a committed line under the generic one. Clamp it.
			const auto readWeight = [&](const toml::table& a_axis, std::string_view a_name, int a_default) {
				const int weight = a_axis["weight"].value_or(a_default);
				if (weight < 0) {
					logger::warn("[tags] {}: negative weight {} clamped to 0 (weights are additive "
					             "specificity, never a penalty)",
						a_name, weight);
					return 0;
				}
				return weight;
			};

			for (auto&& [axisName, axisValue] : *tags) {
				const auto* axisTable = axisValue.as_table();
				if (!axisTable) {
					logger::warn("[tags] {}: expected a table {{ tokens = [...], weight = N }} — ignored", axisName.str());
					continue;
				}
				const auto name = Normalize(axisName.str());
				std::vector<std::string> parsed;
				if (const auto* tokens = (*axisTable)["tokens"].as_array()) {
					for (const auto& token : *tokens) {
						if (const auto text = token.value<std::string>()) {
							const auto norm = Normalize(*text);
							if (!norm.empty()) {
								parsed.push_back(norm);
							}
						}
					}
				}
				if (name.empty() || parsed.empty()) {
					logger::warn("[tags] {}: no valid tokens — ignored", axisName.str());
					continue;
				}
				const auto existing = std::find_if(settings->tagAxes.begin(), settings->tagAxes.end(),
					[&](const TagAxis& a) { return a.name == name; });
				if (existing == settings->tagAxes.end()) {
					TagAxis axis;
					axis.name = name;
					axis.tokens = std::move(parsed);
					axis.weight = readWeight(*axisTable, name, 1);
					settings->tagAxes.push_back(std::move(axis));
					continue;
				}
				// merge into the earlier definition: union tokens, weight last-wins
				for (auto& token : parsed) {
					if (std::find(existing->tokens.begin(), existing->tokens.end(), token) ==
						existing->tokens.end()) {
						existing->tokens.push_back(std::move(token));
					}
				}
				const int weight = readWeight(*axisTable, name, existing->weight);
				if (weight != existing->weight) {
					logger::info("[tags] {}: weight {} -> {} (last-writer-wins across config files)",
						name, existing->weight, weight);
					existing->weight = weight;
				}
			}
		}

		if (const auto* captions = root["captions"].as_table()) {
			// pure scalars, so base-only like [general]/[ppa] — the display
			// language and HUD behavior are the USER's install-wide choices,
			// not something a content overlay should flip
			if (!a_isBase) {
				logger::warn("[captions] in an overlay is ignored — globals come only from the base AudioUtil.toml");
			} else {
				settings->captionsEnabled = (*captions)["enable"].value_or(settings->captionsEnabled);
				settings->captionsLanguage = (*captions)["language"].value_or(settings->captionsLanguage);
				settings->captionsHud = (*captions)["hud"].value_or(settings->captionsHud);
			}
		}

		if (const auto* slots = root["slot"].as_array()) {
			for (const auto& entry : *slots) {
				const auto* table = entry.as_table();
				if (!table) {
					continue;
				}
				Slot slot;
				slot.id = (*table)["id"].value_or(""s);
				slot.root = (*table)["path"].value_or(""s);
				slot.fallbackSlot = Normalize((*table)["fallback"].value_or(""s));
				slot.gagSlot = Normalize((*table)["gag_slot"].value_or(""s));
				// script_only: this slot is played directly by a script via
				// PlayVoiceFromSlot, so the wiring audit skips it (no orphan warning).
				slot.scriptOnly = (*table)["script_only"].value_or(false);
				// variation: optional per-slot schema label. "B" = the partitioned
				// compound-name layout, "D" = the tagged layout (a consumer gates its
				// fact emission on it — AudioUtil's own tag scoring works regardless),
				// anything else (incl. unset) = "A".
				// First letter only, case-insensitive.
				const auto var = (*table)["variation"].value_or(""s);
				const char varC = var.empty() ? 'a' :
					static_cast<char>(std::tolower(static_cast<unsigned char>(var[0])));
				slot.variation = varC == 'b' ? "B" : varC == 'd' ? "D" : "A";
				// best_weight: set = each best-pool line is that many times as likely as each
				// line in the no-repeat bag of lower pools sharing its mix_keep tokens; unset = ladder.
				if (const auto weight = (*table)["best_weight"].value<double>(); weight && std::isfinite(*weight) && *weight > 0.0) {
					slot.bestWeight = static_cast<float>(*weight);
				} else if (table->contains("best_weight")) {
					logger::warn("Slot {}: best_weight must be a finite number above 0 - ladder kept", slot.id);
				}
				if (const auto* keep = (*table)["mix_keep"].as_array()) {
					slot.mixKeep.emplace();
					for (const auto& k : *keep) {
						if (const auto name = k.value<std::string>()) {
							slot.mixKeep->push_back(Normalize(*name));
						} else {
							logger::warn("Slot {}: mix_keep entries must be strings - one ignored, so the bag is not filtered on it", slot.id);
						}
					}
				} else if (table->contains("mix_keep")) {
					// a bare string would leave the bag unfiltered (wrong tone), so say so
					logger::warn("Slot {}: mix_keep must be a list, e.g. [\"mood\"] - ladder kept", slot.id);
				}
				// unset mix_keep = no mixing: the safe reading of a forgotten list
				if (slot.bestWeight && !table->contains("mix_keep")) {
					logger::warn("Slot {}: best_weight needs mix_keep - ladder kept", slot.id);
				}
				if (!slot.bestWeight && table->contains("mix_keep")) {
					logger::warn("Slot {}: mix_keep does nothing without best_weight", slot.id);
				}
				// sex: 'F' female, 'A' all/any (sex-neutral: creatures, sfx pools), else
				// 'M' male (the default). First letter only, case-insensitive.
				const auto sex = (*table)["sex"].value_or(""s);
				slot.sex = 'M';
				if (!sex.empty()) {
					const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(sex[0])));
					slot.sex = c == 'f' ? 'F' : c == 'a' ? 'A' : 'M';
				}
				if (const auto* categories = (*table)["categories"].as_table()) {
					for (auto&& [catName, catValue] : *categories) {
						auto norm = Normalize(catName.str());
						if (const auto* files = catValue.as_array()) {
							auto& list = slot.categories[norm];
							for (const auto& file : *files) {
								if (const auto path = file.value<std::string>()) {
									list.push_back(*path);
								}
							}
						} else if (const auto dir = catValue.value<std::string>()) {
							// string value = one folder to scan (vs array = file list)
							slot.categoryDirs[norm] = *dir;
						} else {
							continue;  // neither form: nothing registered, nothing to name
						}
						slot.categoryNames[std::move(norm)] = std::string{ catName.str() };
					}
				}
				if (slot.id.empty() || (slot.root.empty() && slot.categories.empty() && slot.categoryDirs.empty())) {
					logger::warn("Skipping [[slot]] entry with missing id, or neither path nor categories");
					continue;
				}
				// whole-slot last-wins: a later file redefining an existing id replaces
				// it outright (no per-category deep merge). Match on normalized id.
				const auto idNorm = Normalize(slot.id);
				const auto existing = std::find_if(settings->slots.begin(), settings->slots.end(),
					[&](const Slot& a_s) { return Normalize(a_s.id) == idNorm; });
				if (existing != settings->slots.end()) {
					logger::warn("Slot '{}' redefined by a later config file — replacing the earlier definition", slot.id);
					*existing = std::move(slot);
				} else {
					settings->slots.push_back(std::move(slot));
				}
			}
		}

		if (const auto* remap = root["voicetype_remap"].as_table()) {
			// enable is a base-only global (like [general]/[ppa]/...): carry the
			// prior value forward so a keyless overlay table can't reset it, and
			// ignore+warn an overlay that tries to set it. The remap ENTRIES below
			// stay additive across all files.
			if (a_isBase) {
				settings->voicetypeRemapEnabled = (*remap)["enable"].value_or(settings->voicetypeRemapEnabled);
			} else if (remap->contains("enable")) {
				logger::warn("[voicetype_remap] enable in an overlay is ignored (base-only); its entries still merge");
			}
			for (auto&& [key, value] : *remap) {
				if (key.str() == "enable"sv) {
					continue;
				}
				if (const auto str = value.value<std::string>()) {
					settings->voicetypeRemap[Normalize(key.str())] = Normalize(*str);
				}
			}
		}

		if (const auto* voiceMap = root["voicetype_map"].as_table()) {
			for (auto&& [key, value] : *voiceMap) {
				if (auto slots = ReadSlotList(value); !slots.empty()) {
					settings->voicetypeMap[Normalize(key.str())] = std::move(slots);
				}
			}
		}

		// [race_map] hints accumulate across files; Load sorts the merged list
		// longest-hint-first once all files are in (see the sort there). Sorting
		// per-file would mis-order hints contributed by different files.
		if (const auto* raceMap = root["race_map"].as_table()) {
			for (auto&& [key, value] : *raceMap) {
				if (auto slots = ReadSlotList(value); !slots.empty()) {
					settings->raceMap.emplace_back(Normalize(key.str()), std::move(slots));
				}
			}
		}

		if (const auto* overrides = root["npc_overrides"].as_table()) {
			for (auto&& [key, value] : *overrides) {
				const auto slotID = value.value<std::string>();
				const auto canonical = ParseFormKey(key.str());
				if (!slotID || !canonical) {
					logger::warn("Invalid [npc_overrides] entry '{}' — expected 'Plugin.esp|FormID' = \"SlotId\"",
						key.str());
					continue;
				}
				settings->npcOverrides[*canonical] = *slotID;
			}
		}
		ReadStringMap(root["category_aliases"]["female"].as_table(), settings->femaleAliases, true);
		ReadStringMap(root["category_aliases"]["male"].as_table(), settings->maleAliases, true);
		ReadStringMap(root["male_only_remap"].as_table(), settings->maleOnlyRemap, true);
		ReadStringMap(root["category_fallbacks"]["female"].as_table(), settings->femaleFallbacks, true);
		ReadStringMap(root["category_fallbacks"]["male"].as_table(), settings->maleFallbacks, true);
		ReadStringMap(root["sfx"].as_table(), settings->sfxTable, false);

		if (const auto* groups = root["groups"].as_table()) {
			for (auto&& [key, value] : *groups) {
				if (const auto vol = value.value<double>()) {
					settings->groupVolumes[std::string(key.str())] = static_cast<float>(*vol);
				}
			}
		}

	}

	// Ordered list of config files to merge: base first, then config\*.toml in
	// sorted filename order. Missing base/overlay dir is not an error (an install
	// may ship only overlays, or only the base). Returns paths as strings for
	// toml::parse_file.
	struct ConfigFile
	{
		std::string path;
		bool        isBase;  // the base AudioUtil.toml owns globals; overlays are additive-only
	};

	std::vector<ConfigFile> CollectConfigFiles()
	{
		namespace fs = std::filesystem;
		std::vector<ConfigFile> files;

		const auto base = fs::path(CONFIG_DIR) / std::string(BASE_FILE);
		std::error_code ec;
		if (fs::exists(base, ec)) {
			files.push_back({ base.string(), true });
		}

		const auto overlayDir = fs::path(CONFIG_DIR) / std::string(OVERLAY_SUBDIR);
		std::vector<std::string> overlays;
		// Walk with the non-throwing ec overloads throughout: a missing/unreadable
		// dir leaves `it == end` (clean skip), and a mid-iteration filesystem error
		// stops the walk via the loop condition instead of throwing out of Load
		// (which runs inside an SKSE message handler — an escaped exception crashes).
		auto       it = fs::directory_iterator(overlayDir, ec);
		const auto end = fs::directory_iterator();
		for (; !ec && it != end; it.increment(ec)) {
			std::error_code entryEc;  // separate: a per-entry query must not end the walk
			if (!it->is_regular_file(entryEc) || entryEc) {
				continue;
			}
			auto path = it->path();
			auto ext = path.extension().string();
			std::transform(ext.begin(), ext.end(), ext.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (ext == ".toml") {
				overlays.push_back(path.string());
			}
		}
		// directory_iterator order is unspecified; sort so precedence is deterministic
		std::sort(overlays.begin(), overlays.end());
		for (auto& o : overlays) {
			files.push_back({ std::move(o), false });
		}
		return files;
	}

	bool Load()
	{
		std::scoped_lock lock{ g_loadLock };

		const auto files = CollectConfigFiles();
		if (files.empty()) {
			logger::error("No config files found under {} — keeping previous settings", CONFIG_DIR);
			return false;
		}

		auto settings = std::make_shared<Settings>();
		int merged = 0;
		for (const auto& file : files) {
			toml::table root;
			try {
				root = toml::parse_file(file.path);
			} catch (const toml::parse_error& e) {
				logger::error("Failed to parse {}: {} (line {}) — skipping this file",
					file.path, e.description(), e.source().begin.line);
				continue;
			} catch (const std::exception& e) {
				logger::error("Failed to read {}: {} — skipping this file", file.path, e.what());
				continue;
			}
			MergeFile(settings.get(), root, file.isBase);
			++merged;
			logger::info("Merged config file: {}{}", file.path, file.isBase ? " (base)" : " (overlay)");
		}

		// every file failed to parse — don't clobber working settings with an empty set
		if (merged == 0) {
			logger::error("All {} config file(s) failed to parse — keeping previous settings", files.size());
			return false;
		}

		// [race_map] hints are substring-matched, so precedence must not depend on
		// toml table iteration or file order: longest hint first makes the most
		// specific entry win ("darkelf" and "highelf" both beat "elf")
		std::stable_sort(settings->raceMap.begin(), settings->raceMap.end(),
			[](const auto& a_lhs, const auto& a_rhs) {
				return a_lhs.first.size() > a_rhs.first.size();
			});

		StoreSettings(std::shared_ptr<const Settings>(std::move(settings)));

		const auto& loaded = *Get();
		logger::info("Config loaded from {} file(s): {} slots, {} voicetype mappings, {} sfx entries, flags=0x{:X}, priority={}",
			merged, loaded.slots.size(), loaded.voicetypeMap.size(), loaded.sfxTable.size(),
			loaded.soundFlags, loaded.soundPriority);
		return true;
	}

	std::shared_ptr<const Settings> Get()
	{
		std::scoped_lock lock{ g_settingsLock };
		return g_settings;
	}

	const Slot* FindSlot(const Settings& a_settings, std::string_view a_id)
	{
		// Match on the normalized id so slot lookups are case- AND space-insensitive
		// (the documented contract). Callers pass ids from mixed sources — some raw
		// (npc_overrides, voicetype_map, pc slots), some already normalized (a slot's
		// fallback) — so normalize both sides here rather than trusting the caller.
		const auto idNorm = Normalize(a_id);
		for (const auto& slot : a_settings.slots) {
			if (Normalize(slot.id) == idNorm) {
				return &slot;
			}
		}
		return nullptr;
	}
}
