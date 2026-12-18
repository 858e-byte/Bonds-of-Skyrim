// Bonds of Skyrim - BondsOfSkyrim.dll
// Copyright (C) 2026 nozarashi001
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later
// version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
// warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with this program (LICENSE.txt).
// If not, see <https://www.gnu.org/licenses/>.
//
// Built with CommonLibSSE-NG (GPL-3.0-or-later WITH Modding Exception AND GPL-3.0 Linking Exception).

// BondsOfSkyrim.dll : valeurs par PNJ de Bonds of Skyrim (delais, lassitude), gardees dans la sauvegarde (co-save SKSE).
//
// Papyrus (script AML_Native, fonctions globales)
//   AML_Native.IsLoaded()                      -> true (la DLL est la)
//   AML_Native.GetValue(acteur, cle, defaut)   -> la valeur, ou defaut
//   AML_Native.SetValue(acteur, cle, valeur)
//   AML_Native.ClearActor(acteur)              -> oublie tout sur ce PNJ
//   AML_Native.SetRoll(id, valeur) / GetRoll(id) -> globale d'BondsOfSkyrim.esp (id local), sans attendre une image
//   AML_Native.UIReady()                       -> la vue existe et PrismaUI repond
//   AML_Native.OpenUI(donnees, pause)          -> Show + Focus (jeu en pause ou non) + amlOpen(donnees)
//   AML_Native.CloseUI()                       -> Unfocus + Hide
//   ModEvent "AML_UIAction" ("act", numero)    <- amlAction("<numero>")  <- un sujet choisi (l'ecran se ferme)
//   ModEvent "AML_UIAction" ("close", 0)       <- amlClose("")           <- Echap
// Les jauges (amitie, romance) restent en rangs de faction : les conditions de dialogue les lisent.

#include "PrismaUI_API.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <random>
#include <chrono>
#include <bit>
#include <cctype>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <filesystem>
#include <string>
#include <thread>

namespace
{
	using Values = std::unordered_map<std::string, float>;

	// 0.14.9 : Papyrus peut changer l'ecriture d'un mot ("on" devient "On") selon les mods charges. Une cle s'ecrit donc toujours
	// en minuscules, sinon une valeur sauvegardee ne serait plus retrouvee si la liste de mods change.
	void Normalize(std::string& a_key)
	{
		std::transform(a_key.begin(), a_key.end(), a_key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	}

	std::mutex g_lock;
	std::unordered_map<RE::FormID, Values> g_data;

	constexpr std::size_t kMaxReasons = 16;  // 0.14.90 : raisons par PNJ
	// 0.14.90 : les raisons d'un PNJ (voir AddReason plus bas)
	struct Reason
	{
		std::uint16_t type = 0;
		std::uint8_t axis = 0;
		bool fade = false;
		std::int16_t value = 0;
		float start = 0.0f;
		float end = 0.0f;  // 0 = pour toujours
	};
	std::unordered_map<RE::FormID, std::vector<Reason>> g_reasons;
	// 0.14.98 : le bouche a oreille. Ce qu'une personne a entendu dire, garde par sa base (TESNPC : ses liens du jeu sont entre bases),
	// et verse dans ses raisons la premiere fois qu'on la regarde (Opinion, TopReasons) : rien ne cherche les PNJ hors de vue.
	std::unordered_map<RE::FormID, std::vector<Reason>> g_heard;

	constexpr std::uint32_t kUniqueId = 'AMLS';
	constexpr std::uint32_t kRecord = 'DATA';
	constexpr std::uint32_t kVersion = 1;
	constexpr std::uint32_t kReasonRecord = 'RSNS';  // 0.14.90 ; une DLL plus ancienne l'ignore (enregistrement inconnu)
	constexpr std::uint32_t kReasonVersion = 1;
	constexpr std::uint32_t kHeardRecord = 'HEAR';  // 0.14.98 ; une DLL plus ancienne l'ignore
	constexpr std::uint32_t kHeardVersion = 1;

	// ---------------------------------------------------------------- le menu (PrismaUI)

	PRISMA_UI_API::IVPrismaUI1* g_prisma = nullptr;
	PrismaView g_view = 0;
	bool g_domReady = false;
	// 0.14.76 (see MenuKeySink): closes by the page, the close count when the DLL showed the waiting menu, that menu shown, the last close
	std::atomic<int> g_closeCount{ 0 };
	std::atomic<int> g_closeAtPress{ -1 };
	std::atomic<bool> g_waiting{ false };
	std::atomic<long long> g_closedAtMs{ 0 };
	std::atomic<RE::FormID> g_waitingFor{ 0 };
	std::atomic<long long> g_pressAtMs{ 0 };  // 0.14.82: when the DLL saw the last G (Papyrus logs how long the hold took after it)
	void LoadTable();  // 0.14.77, further down
	void RegisterWitness();  // 0.14.97, further down (Relations V2 step 6)
	void ResetCrimes();      // 0.14.101, further down (the player's crime counts at each load)

	long long NowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	constexpr auto kViewPath = "AML_Interact/index.html";
	constexpr auto kEvent = "AML_UIAction";

	// Un ModEvent Papyrus doit partir du fil du jeu : la page appelle depuis le fil de PrismaUI.
	void SendModEvent(std::string a_arg, float a_num)
	{
		SKSE::GetTaskInterface()->AddTask([arg = std::move(a_arg), a_num]() {
			SKSE::ModCallbackEvent ev{ kEvent, RE::BSFixedString(arg.c_str()), a_num, nullptr };
			SKSE::GetModCallbackEventSource()->SendEvent(&ev);
		});
	}

	// ---------------------------------------------------------------- 0.14.102 : le menu Scaleform a la place de la page PrismaUI
	// Sa demande du 30/11 (prototype 0.3 vu en jeu) : brancher le menu natif sur les vrais sujets. Il reste une DLL a part
	// (BondsOfSkyrim_NativeMenu.dll) ; les deux se parlent par la messagerie de SKSE. Le menu natif dit bonjour au chargement
	// (avec UseForBonds de son INI) ; ensuite Bonds lui envoie exactement le texte qu'il enverrait a la page (amlOpen / amlAppend), et il
	// renvoie le numero du sujet choisi ou la fermeture. Sans lui, ou avec UseForBonds = 0 : la page PrismaUI, comme avant.
	constexpr auto          kNativePlugin = "BondsOfSkyrim_NativeMenu";
	constexpr std::uint32_t kNmHello = 0x424E4849;      // BNHI  menu natif -> Bonds : "1" = a utiliser pour Bonds
	constexpr std::uint32_t kNmOpen = 0x424E4F50;       // BNOP  Bonds -> menu natif : ouvrir ou remplir (texte du menu)
	constexpr std::uint32_t kNmAppend = 0x424E4150;     // BNAP  Bonds -> menu natif : lignes des addons
	constexpr std::uint32_t kNmClose = 0x424E434C;      // BNCL  Bonds -> menu natif : fermer
	constexpr std::uint32_t kNmAct = 0x424E4143;        // BNAC  menu natif -> Bonds : numero du sujet choisi
	constexpr std::uint32_t kNmUserClose = 0x424E5858;  // BNXX  menu natif -> Bonds : ferme par le joueur (Echap, G)
	constexpr std::uint32_t kNmGone = 0x424E474E;       // BNGN  menu natif -> Bonds : plus a l'ecran
	constexpr std::uint32_t kNmKey = 0x424E4B59;        // BNKY  menu natif -> Bonds : nouvelle touche du menu (comme « Menu key » du MCM)
	void SetValue(RE::StaticFunctionTag*, RE::Actor* a_actor, std::string a_key, float a_value);  // plus bas
	std::atomic_bool        g_native{ false };
	std::atomic_bool        g_nativeShown{ false };
	float                   PlayerValue(const char* a_key, float a_default);  // plus bas

	void NativeSend(std::uint32_t a_type, const std::string& a_data)
	{
		if (const auto m = SKSE::GetMessagingInterface()) {
			m->Dispatch(a_type, const_cast<char*>(a_data.c_str()), static_cast<std::uint32_t>(a_data.size() + 1), kNativePlugin);
		}
	}

	// le texte du menu, precede de la touche qui ferme (G de Bonds) et de la pause choisie au MCM
	void NativeOpen(const std::string& a_data, bool a_pause)
	{
		g_nativeShown = true;
		const auto key = static_cast<int>(PlayerValue("menukey", 34.0f));
		NativeSend(kNmOpen, "K|" + std::to_string(key) + "\nP|" + (a_pause ? "1" : "0") + "\n" + a_data);
	}

	bool ViewShown()
	{
		if (g_native.load()) {
			return g_nativeShown.load();
		}
		return g_prisma && g_view && !g_prisma->IsHidden(g_view);
	}

	void OnNativeMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) {
			return;
		}
		const std::string text = a_msg->data && a_msg->dataLen ? std::string(static_cast<const char*>(a_msg->data)) : std::string();
		switch (a_msg->type) {
		case kNmHello:
			g_native = text == "1";
			logger::info("menu natif : {}", g_native.load() ? "utilise a la place de PrismaUI" : "present, mais UseForBonds = 0 (PrismaUI)");
			break;
		case kNmAct:
			g_nativeShown = false;
			g_waiting = false;
			logger::info("le menu natif choisit : {}", text);
			SendModEvent("act", static_cast<float>(std::atoi(text.c_str())));
			break;
		case kNmUserClose:
			g_closeCount++;
			g_closedAtMs = NowMs();
			g_waiting = false;
			g_nativeShown = false;
			SendModEvent("close", 0.0f);
			break;
		case kNmGone:
			g_nativeShown = false;
			break;
		case kNmKey:
			{
				// sa demande du 30/11 : changer la touche en jeu depuis le menu ; gardee comme le MCM la garde, puis le script la reprend (Register)
				const int key = std::atoi(text.c_str());
				const auto player = RE::PlayerCharacter::GetSingleton();
				if (key > 0 && key < 0x100 && player) {
					SetValue(nullptr, player, "menuKey", static_cast<float>(key));
					logger::info("menu natif : nouvelle touche du menu 0x{:02X}", key);
					SendModEvent("menukey", static_cast<float>(key));
				}
				break;
			}
		default:
			break;
		}
	}

	void CloseView()
	{
		if (g_native.load()) {
			if (g_nativeShown.exchange(false)) {
				NativeSend(kNmClose, "");
			}
			return;
		}
		if (!g_prisma || !g_view) {
			return;
		}
		if (g_prisma->HasFocus(g_view)) {
			g_prisma->Unfocus(g_view);
		}
		if (!g_prisma->IsHidden(g_view)) {
			g_prisma->Hide(g_view);
		}
	}

	// 0.14.62 : le texte tape dans la page arrive en UTF-8 ; le jeu ecrit ses noms en Latin-1. Les accents courants sont gardes ; le reste,
	// les caracteres de controle et "|" (le separateur du menu) sont retires.
	std::string ToGameText(const char* a_text)
	{
		std::string out;
		if (!a_text) {
			return out;
		}
		for (auto* p = reinterpret_cast<const unsigned char*>(a_text); *p && out.size() < 24; ++p) {
			if (*p < 0x80) {
				if (*p >= 0x20 && *p != '|') {
					out.push_back(static_cast<char>(*p));
				}
			} else if ((*p == 0xC2 || *p == 0xC3) && (p[1] & 0xC0) == 0x80) {
				out.push_back(static_cast<char>(*p == 0xC2 ? p[1] : p[1] + 0x40));
				++p;
			}
		}
		return out;
	}

	void CreateView()
	{
		g_prisma = static_cast<PRISMA_UI_API::IVPrismaUI1*>(PRISMA_UI_API::RequestPluginAPI(PRISMA_UI_API::InterfaceVersion::V1));
		if (!g_prisma) {
			logger::warn("PrismaUI introuvable : le menu d'interactions est desactive");
			return;
		}
		g_view = g_prisma->CreateView(kViewPath, [](PrismaView a_view) {
			g_domReady = true;
			logger::info("vue {} prete", a_view);
		});
		g_prisma->RegisterJSListener(g_view, "amlAction", [](const char* a_arg) {
			const float number = a_arg ? static_cast<float>(std::atoi(a_arg)) : -1.0f;
			logger::info("la page choisit : {}", number);
			SKSE::GetTaskInterface()->AddTask([]() { CloseView(); });
			SendModEvent("act", number);
		});
		// 0.14.62 : le nom de famille tape dans la page de la maison : ModEvent "AML_UIAction" ("name:<texte>", 3930)
		g_prisma->RegisterJSListener(g_view, "amlText", [](const char* a_arg) {
			auto text = ToGameText(a_arg);
			SKSE::GetTaskInterface()->AddTask([]() { CloseView(); });
			SendModEvent("name:" + text, 3930.0f);
		});
		g_prisma->RegisterJSListener(g_view, "amlClose", [](const char*) {
			g_closeCount++;                                          // 0.14.76: a G that Papyrus handles after this does not reopen
			g_closedAtMs = NowMs();
			g_waiting = false;
			SKSE::GetTaskInterface()->AddTask([]() { CloseView(); });
			SendModEvent("close", 0.0f);
		});
		g_prisma->Hide(g_view);
		logger::info("vue {} creee ({})", g_view, kViewPath);
	}

	bool UIReady(RE::StaticFunctionTag*)
	{
		if (g_native.load()) {
			return true;  // 0.14.102 : le menu Scaleform, meme sans PrismaUI
		}
		return g_prisma && g_view && g_domReady && g_prisma->IsValid(g_view);
	}

	// ---------------------------------------------------------------- 0.14.76 : le menu sans attendre Papyrus
	// Un joueur (27/11) : 15 s entre G et le menu sur une liste de mods chargee en scripts, et le menu qui se rouvre apres l'avoir ferme.
	// Papyrus recoit G et prepare les sujets en retard ; un G pour fermer, traite en retard, rouvrait le menu. Maintenant la DLL voit G
	// elle-meme : elle montre tout de suite le menu, avec le nom de la personne et "One moment..." ; Papyrus le remplit quand il est pret.
	// Chaque fermeture par la page (Echap, G) est comptee : un G que Papyrus traite apres une fermeture qui l'a suivi est ignore.
	float PlayerValue(const char* a_key, float a_default)
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return a_default;
		}
		std::scoped_lock lock(g_lock);
		const auto it = g_data.find(player->GetFormID());
		if (it == g_data.end()) {
			return a_default;
		}
		const auto v = it->second.find(a_key);
		return v == it->second.end() ? a_default : v->second;
	}

	// 0.14.78 : le style du menu choisi au MCM ("Menu style"), en premiere ligne de chaque ouverture.
	// 0.14.79 : 0 a 13 (integres), ou 99 = le style d'un joueur, un fichier styles\<nom>.css de la page ; son nom est garde par le MCM
	// (dans la sauvegarde) et redonne ici a chaque chargement (SetCustomStyle).
	std::mutex g_styleLock;
	std::string g_customStyle;

	std::string CleanStyleName(std::string a_name)
	{
		std::erase_if(a_name, [](char c) { return c == '|' || c == '\n' || c == '\r' || c == '/' || c == '\\'; });
		return a_name;
	}

	std::string StyleLine()
	{
		const int style = static_cast<int>(PlayerValue("menustyle", 0.0f));
		if (style == 99) {
			std::scoped_lock lock(g_styleLock);
			if (!g_customStyle.empty()) {
				return "U|99|" + g_customStyle + "\n";
			}
		}
		return "U|" + std::to_string(std::clamp(style, 0, 63)) + "\n";
	}

	// 0.14.81: the same line for Player Interaction's menu (AMLS_Solo sends it before its own data): one look for both menus
	std::string MenuStyleLine(RE::StaticFunctionTag*)
	{
		return StyleLine();
	}

	void SetCustomStyle(RE::StaticFunctionTag*, std::string a_name)
	{
		std::scoped_lock lock(g_styleLock);
		g_customStyle = CleanStyleName(std::move(a_name));
	}

	// the players' styles: every .css file in Data\PrismaUI\views\AML_Interact\styles (seen through MO2 too), sorted by name
	std::vector<std::string> CustomStyles(RE::StaticFunctionTag*)
	{
		std::vector<std::string> names;
		std::error_code ec;
		const std::filesystem::path dir = std::filesystem::current_path(ec) / "Data" / "PrismaUI" / "views" / "AML_Interact" / "styles";
		for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
			const auto& path = it->path();
			std::string ext = path.extension().string();
			std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (it->is_regular_file(ec) && ext == ".css") {
				const std::string name = CleanStyleName(path.stem().string());
				if (!name.empty() && names.size() < 100) {
					names.push_back(name);
				}
			}
		}
		std::sort(names.begin(), names.end());
		logger::info("menu styles of players: {} in {}", names.size(), dir.string());
		return names;
	}

	void ShowWaiting(RE::Actor* a_actor)
	{
		std::string name = a_actor->GetDisplayFullName() ? a_actor->GetDisplayFullName() : "";
		name.erase(std::remove(name.begin(), name.end(), '|'), name.end());
		const std::string data = StyleLine() + "N|" + name + "|||0||0|0\nC|wait|One moment...|" + name + " is thinking. G: never mind.\n";
		if (g_native.load()) {
			// 0.14.102 : le menu natif prend les touches tout de suite (G l'annule, comme la page)
			NativeOpen(data, PlayerValue("menupause", 0.0f) == 1.0f);
			g_waiting = true;
			g_waitingFor = a_actor->GetFormID();
			g_closeAtPress = g_closeCount.load();
			logger::info("G : menu d'attente (natif) pour {:08X}", a_actor->GetFormID());
			return;
		}
		g_prisma->Show(g_view);
		// 0.14.80 (his test of 28/11: "it holds me in place while the NPCs move", and the pause is not immersive): the waiting menu no longer
		// takes the controls; you can still move and look. The menu takes them when it is filled (OpenUI). With the MCM's pause, as before.
		if (PlayerValue("menupause", 0.0f) == 1.0f) {
			g_prisma->Focus(g_view, true);
		}
		g_prisma->InteropCall(g_view, "amlOpen", data.c_str());
		g_waiting = true;
		g_waitingFor = a_actor->GetFormID();
		g_closeAtPress = g_closeCount.load();
		logger::info("G : menu d'attente pour {:08X}", a_actor->GetFormID());
	}

	class MenuKeySink : public RE::BSTEventSink<RE::InputEvent*>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
		{
			if (!a_event || !UIReady(nullptr)) {
				return RE::BSEventNotifyControl::kContinue;
			}
			if (ViewShown()) {
				// 0.14.80: the waiting menu without the controls: G again gives up (0.14.102: the native menu sees G itself)
				if (!g_native.load() && g_waiting.load() && !g_prisma->HasFocus(g_view)) {
					for (auto e = *a_event; e; e = e->next) {
						const auto b = e->AsButtonEvent();
						if (b && b->IsDown() && b->GetDevice() == RE::INPUT_DEVICE::kKeyboard &&
							b->GetIDCode() == static_cast<std::uint32_t>(PlayerValue("menukey", 34.0f))) {
							g_closeCount++;                          // Papyrus sees it (ClosedWhileWaiting) and lets the person go
							g_closedAtMs = NowMs();
							g_waiting = false;
							SKSE::GetTaskInterface()->AddTask([]() { CloseView(); });
							logger::info("G : attente annulee");
							break;
						}
					}
				}
				return RE::BSEventNotifyControl::kContinue;          // shown with the controls: the page itself closes on G
			}
			for (auto e = *a_event; e; e = e->next) {
				const auto b = e->AsButtonEvent();
				if (!b || !b->IsDown() || b->GetDevice() != RE::INPUT_DEVICE::kKeyboard ||
					b->GetIDCode() != static_cast<std::uint32_t>(PlayerValue("menukey", 34.0f))) {
					continue;
				}
				if (PlayerValue("dialogueonly", 0.0f) == 1.0f || NowMs() - g_closedAtMs.load() < 800) {
					return RE::BSEventNotifyControl::kContinue;
				}
				g_closeAtPress = g_closeCount.load();                // this press: Papyrus handles it unless a close comes after it
				g_pressAtMs = NowMs();
				const auto ui = RE::UI::GetSingleton();
				if (!ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME) || ui->IsMenuOpen(RE::Console::MENU_NAME)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const auto pick = RE::CrosshairPickData::GetSingleton();
				const auto ref = pick ? pick->GetActiveTarget().get() : nullptr;
				const auto actor = ref ? ref->As<RE::Actor>() : nullptr;
				const auto player = RE::PlayerCharacter::GetSingleton();
				if (!actor || !player || actor == player || actor->IsDead() || actor->GetPosition().GetDistance(player->GetPosition()) > 512.0f) {
					return RE::BSEventNotifyControl::kContinue;      // Papyrus says why ("Look at someone first", "Get closer")
				}
				// 0.14.152 (his test of 08/12: G on his horse showed "aerolf's Horse - One moment...", and Player Interaction's Farm only came
				// once he had looked away): an animal or a creature is not for this menu (Papyrus lets it go since 0.14.145), so no waiting menu
				const auto race = actor->GetRace();
				if (!race || !race->HasKeywordString("ActorTypeNPC")) {
					return RE::BSEventNotifyControl::kContinue;
				}
				ShowWaiting(actor);
				return RE::BSEventNotifyControl::kContinue;
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	MenuKeySink g_keySink;

	int CloseCount(RE::StaticFunctionTag*) { return g_closeCount.load(); }
	// 0.14.82: seconds since the DLL saw G (-1: never)
	float SincePress(RE::StaticFunctionTag*) { return g_pressAtMs.load() ? static_cast<float>(NowMs() - g_pressAtMs.load()) / 1000.0f : -1.0f; }
	// 0.14.82 (his test of 28/11: "[...]" for every subject of "About our affairs..."): the game never put the alias's name in a player
	// topic's text. The topics of the plain dialogue get their words here, before the list is shown (one call for all of them).
	void SetTopicTexts(RE::StaticFunctionTag*, std::vector<RE::TESTopic*> a_topics, std::vector<std::string> a_texts)
	{
		for (std::size_t i = 0; i < a_topics.size() && i < a_texts.size(); i++) {
			if (a_topics[i]) {
				a_topics[i]->fullName = a_texts[i].c_str();
			}
		}
	}
	int CloseCountAtPress(RE::StaticFunctionTag*) { return g_closeAtPress.load(); }
	bool WaitingShown(RE::StaticFunctionTag*) { return g_waiting.load() && UIReady(nullptr) && ViewShown(); }
	// the person the waiting menu is for (the crosshair may be gone once the menu has the focus)
	RE::Actor* WaitingFor(RE::StaticFunctionTag*) { return g_waitingFor ? RE::TESForm::LookupByID<RE::Actor>(g_waitingFor.load()) : nullptr; }

	void OpenUI(RE::StaticFunctionTag*, std::string a_data, bool a_pause)
	{
		if (!UIReady(nullptr)) {
			return;
		}
		g_waiting = false;
		const std::string data = StyleLine() + a_data;               // 0.14.78
		if (g_native.load()) {
			NativeOpen(data, a_pause);                                // 0.14.102
			return;
		}
		g_prisma->Show(g_view);
		g_prisma->Focus(g_view, a_pause);
		g_prisma->InteropCall(g_view, "amlOpen", data.c_str());
	}

	// 0.14.86 (his question of 28/11: still a few seconds before the menu): the menu shows with Bonds' own subjects first; the addons'
	// lines (Estate, Business, the stall, Secrets) are added to the open page afterwards. Nothing if the page is closed or still waiting.
	void AppendUI(RE::StaticFunctionTag*, std::string a_data)
	{
		if (!UIReady(nullptr) || g_waiting.load() || !ViewShown() || a_data.empty()) {
			return;
		}
		if (g_native.load()) {
			NativeSend(kNmAppend, a_data);                           // 0.14.102
			return;
		}
		g_prisma->InteropCall(g_view, "amlAppend", a_data.c_str());
	}

	void CloseUI(RE::StaticFunctionTag*)
	{
		g_waiting = false;
		CloseView();
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			CreateView();
			LoadTable();                                             // 0.14.77
			RegisterWitness();                                       // 0.14.97
		}
		if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
			ResetCrimes();                                           // 0.14.101
		}
		if (a_msg->type == SKSE::MessagingInterface::kInputLoaded) {   // 0.14.76: G seen here, not only by Papyrus
			if (const auto input = RE::BSInputDeviceManager::GetSingleton()) {
				input->AddEventSink<RE::InputEvent*>(&g_keySink);
			}
		}
	}

	// ---------------------------------------------------------------- 0.14.80 : les faits d'un PNJ lus en une fois
	// Son test du 28/11 : plusieurs secondes de "One moment..." avec un adulte (pas un enfant). Avant le menu, les scripts posent au jeu une
	// centaine de questions (est-il dans telle faction, sa competence de base), et chaque appel de Papyrus sur un acteur attend une image.
	// PrimeFacts (une seule attente) lit ici toutes les factions et les 18 competences de base de la personne et du joueur ; ensuite
	// CachedInFaction et CachedBaseAV repondent tout de suite depuis cette copie (-1 si la personne n'a pas ete lue : l'ancien chemin).
	struct ActorFacts
	{
		std::unordered_map<RE::FormID, std::int32_t> ranks;     // faction -> rang (la base, puis les changements par-dessus)
		std::unordered_map<std::string, float>       skills;    // nom de la valeur, en minuscules -> valeur de base
		long long                                    at = 0;    // NowMs() de la lecture
	};
	std::mutex                                     g_factsLock;
	std::unordered_map<RE::FormID, ActorFacts>     g_facts;
	constexpr const char*                          kSkills[] = { "OneHanded", "TwoHanded", "Block", "HeavyArmor", "Smithing", "Destruction", "Conjuration",
		"Alteration", "Illusion", "Restoration", "Enchanting", "Sneak", "Lockpicking", "Pickpocket", "LightArmor", "Marksman", "Alchemy", "Speechcraft" };

	void ReadFacts(RE::Actor* a_actor)
	{
		if (!a_actor) {
			return;
		}
		ActorFacts facts;
		a_actor->VisitFactions([&facts](RE::TESFaction* a_faction, std::int8_t a_rank) {
			if (a_faction) {
				facts.ranks[a_faction->GetFormID()] = a_rank;   // changes come after the base: they win, as in the game
			}
			return false;
		});
		if (const auto owner = a_actor->AsActorValueOwner()) {
			for (const auto name : kSkills) {
				const auto av = RE::ActorValueList::LookupActorValueByName(name);
				if (av != RE::ActorValue::kNone) {
					std::string key = name;
					Normalize(key);
					facts.skills[key] = owner->GetBaseActorValue(av);
				}
			}
		}
		facts.at = NowMs();
		std::scoped_lock lock(g_factsLock);
		g_facts[a_actor->GetFormID()] = std::move(facts);
	}

	// 0.14.88 (his test of 28/11: the snapshot still 0.9 to 1.5 s before the menu): fifteen questions Snapshot and NpcRefusal asked the game one by
	// one (a wait of a frame each), read here in one go on the main thread. -1 everywhere when there is nobody.
	// 0 dead, 1 child, 2 has ActorTypeNPC, 3 unique, 4 in combat, 5 hostile to the player, 6 their sex, 7 the player's sex, 8 in an interior,
	// 9 the player's gold, 10 the player's Speech, 11 their Speech, 12 at an inn, 13 rain or snow outside, 14 player in combat
	std::vector<std::int32_t> NpcFacts(RE::StaticFunctionTag*, RE::Actor* a_actor, RE::BGSKeyword* a_npc, RE::BGSKeyword* a_inn)
	{
		std::vector<std::int32_t> f(15, -1);
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!a_actor || !player) {
			return f;
		}
		const auto base = a_actor->GetActorBase();
		const auto pbase = player->GetActorBase();
		f[0] = a_actor->IsDead() ? 1 : 0;
		f[1] = a_actor->IsChild() ? 1 : 0;
		f[2] = a_npc && a_actor->HasKeyword(a_npc) ? 1 : 0;
		f[3] = base && base->IsUnique() ? 1 : 0;
		f[4] = a_actor->IsInCombat() ? 1 : 0;
		f[5] = a_actor->IsHostileToActor(player) ? 1 : 0;
		f[6] = base ? static_cast<std::int32_t>(base->GetSex()) : -1;
		f[7] = pbase ? static_cast<std::int32_t>(pbase->GetSex()) : -1;
		const auto cell = a_actor->GetParentCell();
		f[8] = cell && cell->IsInteriorCell() ? 1 : 0;
		f[9] = player->GetGoldAmount();
		f[10] = static_cast<std::int32_t>(player->AsActorValueOwner()->GetActorValue(RE::ActorValue::kSpeech));
		f[11] = static_cast<std::int32_t>(a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kSpeech));
		const auto loc = a_actor->GetCurrentLocation();
		f[12] = loc && a_inn && loc->HasKeyword(a_inn) ? 1 : 0;
		const auto sky = RE::Sky::GetSingleton();
		const auto w = sky ? sky->currentWeather : nullptr;
		f[13] = w && (w->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) || w->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow)) ? 1 : 0;
		f[14] = player->IsInCombat() ? 1 : 0;
		return f;
	}

	void PrimeFacts(RE::StaticFunctionTag*, RE::Actor* a_actor)
	{
		{
			std::scoped_lock lock(g_factsLock);
			g_facts.clear();
		}
		ReadFacts(a_actor);
		ReadFacts(RE::PlayerCharacter::GetSingleton());
	}

	// 1 / 0, or -1: this person was not read in the last 10 seconds (the script asks the game itself then)
	std::int32_t CachedInFaction(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_factionId)
	{
		if (!a_actor) {
			return -1;
		}
		std::scoped_lock lock(g_factsLock);
		const auto it = g_facts.find(a_actor->GetFormID());
		if (it == g_facts.end() || NowMs() - it->second.at > 10000) {
			return -1;
		}
		const auto r = it->second.ranks.find(static_cast<RE::FormID>(a_factionId));
		return r != it->second.ranks.end() && r->second >= 0 ? 1 : 0;
	}

	float CachedBaseAV(RE::StaticFunctionTag*, RE::Actor* a_actor, std::string a_name)
	{
		if (!a_actor) {
			return -1.0f;
		}
		Normalize(a_name);
		std::scoped_lock lock(g_factsLock);
		const auto it = g_facts.find(a_actor->GetFormID());
		if (it == g_facts.end() || NowMs() - it->second.at > 10000) {
			return -1.0f;
		}
		const auto s = it->second.skills.find(a_name);
		return s == it->second.skills.end() ? -1.0f : s->second;
	}

	// ---------------------------------------------------------------- les fonctions Papyrus (script AML_Native)

	bool IsLoaded(RE::StaticFunctionTag*)
	{
		return true;
	}

	float GetValue(RE::StaticFunctionTag*, RE::Actor* a_actor, std::string a_key, float a_default)
	{
		if (!a_actor) {
			return a_default;
		}
		Normalize(a_key);
		std::scoped_lock lock(g_lock);
		const auto it = g_data.find(a_actor->GetFormID());
		if (it == g_data.end()) {
			return a_default;
		}
		const auto jt = it->second.find(a_key);
		return jt == it->second.end() ? a_default : jt->second;
	}

	void SetValue(RE::StaticFunctionTag*, RE::Actor* a_actor, std::string a_key, float a_value)
	{
		if (!a_actor) {
			return;
		}
		Normalize(a_key);
		std::scoped_lock lock(g_lock);
		g_data[a_actor->GetFormID()][a_key] = a_value;
	}

	void ClearActor(RE::StaticFunctionTag*, RE::Actor* a_actor)
	{
		if (!a_actor) {
			return;
		}
		std::scoped_lock lock(g_lock);
		g_data.erase(a_actor->GetFormID());
		g_reasons.erase(a_actor->GetFormID());
	}

	// ---------------------------------------------------------------- 0.14.90 : les raisons (ETUDE_RELATIONS_V2.md, etape 1)
	// Une raison = pourquoi un PNJ pense ce qu'il pense de toi : un type (le texte est cote Papyrus, AML_Reasons), un axe (0 affection,
	// 1 attirance, 2 confiance, 3 respect), une valeur (-100 a 100), le jour de jeu ou elle a commence et celui ou elle finit (0 = pour
	// toujours). Une raison qui s'efface (fade) perd sa valeur peu a peu jusqu'a sa fin ; sinon elle reste entiere jusqu'a sa fin.
	// Le lien ne s'use pas avec le temps : seules les raisons datees passent. 16 raisons au plus par PNJ (les plus faibles partent).

	float ReasonNow(const Reason& r, float a_now)
	{
		if (r.end <= 0.0f) {
			return static_cast<float>(r.value);
		}
		if (a_now >= r.end) {
			return 0.0f;
		}
		if (!r.fade || r.end <= r.start) {
			return static_cast<float>(r.value);
		}
		const float left = (r.end - a_now) / (r.end - r.start);
		return static_cast<float>(r.value) * std::clamp(left, 0.0f, 1.0f);
	}

	// sans verrou : l'appelant le tient
	void DropExpired(std::vector<Reason>& a_list, float a_now)
	{
		std::erase_if(a_list, [a_now](const Reason& r) { return r.end > 0.0f && a_now >= r.end; });
	}

	// 0.14.98, sans verrou (l'appelant le tient) : ce que la personne a entendu dire entre dans ses raisons (le plus fort par sorte)
	void MergeHeard(RE::Actor* a_actor, float a_now)
	{
		const auto base = a_actor ? a_actor->GetActorBase() : nullptr;
		if (!base) {
			return;
		}
		const auto it = g_heard.find(base->GetFormID());
		if (it == g_heard.end()) {
			return;
		}
		auto& list = g_reasons[a_actor->GetFormID()];
		for (const auto& h : it->second) {
			if (h.end > 0.0f && a_now >= h.end) {
				continue;
			}
			const auto jt = std::find_if(list.begin(), list.end(), [&h](const Reason& x) { return x.type == h.type; });
			if (jt != list.end()) {
				if (std::abs(h.value) > std::abs(jt->value)) {
					*jt = h;
				}
			} else if (list.size() < kMaxReasons) {
				list.push_back(h);
			}
		}
		g_heard.erase(it);
	}

	// a_mode : 0 remplace, 1 ajoute a la valeur d'aujourd'hui (borne -100..100), 2 garde la plus forte
	void AddReason(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_type, std::int32_t a_axis, std::int32_t a_value, float a_days,
		bool a_fade, std::int32_t a_mode, float a_now)
	{
		if (!a_actor || a_type <= 0 || a_axis < 0 || a_axis > 3) {
			return;
		}
		std::scoped_lock lock(g_lock);
		auto& list = g_reasons[a_actor->GetFormID()];
		DropExpired(list, a_now);
		Reason r;
		r.type = static_cast<std::uint16_t>(a_type);
		r.axis = static_cast<std::uint8_t>(a_axis);
		r.fade = a_fade;
		r.start = a_now;
		r.end = a_days > 0.0f ? a_now + a_days : 0.0f;
		const auto it = std::find_if(list.begin(), list.end(), [a_type](const Reason& x) { return x.type == a_type; });
		int value = std::clamp(a_value, -100, 100);
		if (it != list.end()) {
			const int old = static_cast<int>(std::lround(ReasonNow(*it, a_now)));
			if (a_mode == 1) {
				value = std::clamp(old + a_value, -100, 100);
			} else if (a_mode == 2 && std::abs(old) >= std::abs(value)) {
				return;
			}
			r.value = static_cast<std::int16_t>(value);
			*it = r;
			if (r.value == 0 && r.end <= 0.0f) {
				list.erase(it);
			}
			return;
		}
		if (value == 0) {
			return;
		}
		r.value = static_cast<std::int16_t>(value);
		if (list.size() >= kMaxReasons) {
			// la plus faible aujourd'hui laisse sa place, si elle est plus faible que la nouvelle
			auto weakest = std::min_element(list.begin(), list.end(), [a_now](const Reason& x, const Reason& y) {
				return std::abs(ReasonNow(x, a_now)) < std::abs(ReasonNow(y, a_now));
			});
			if (std::abs(ReasonNow(*weakest, a_now)) >= std::abs(static_cast<float>(value))) {
				return;
			}
			*weakest = r;
			return;
		}
		list.push_back(r);
	}

	void RemoveReason(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_type)
	{
		if (!a_actor) {
			return;
		}
		std::scoped_lock lock(g_lock);
		const auto it = g_reasons.find(a_actor->GetFormID());
		if (it != g_reasons.end()) {
			std::erase_if(it->second, [a_type](const Reason& r) { return r.type == a_type; });
			if (it->second.empty()) {
				g_reasons.erase(it);
			}
		}
	}

	std::int32_t ReasonValue(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_type, float a_now)
	{
		if (!a_actor) {
			return 0;
		}
		std::scoped_lock lock(g_lock);
		const auto it = g_reasons.find(a_actor->GetFormID());
		if (it == g_reasons.end()) {
			return 0;
		}
		for (const auto& r : it->second) {
			if (r.type == a_type) {
				return static_cast<std::int32_t>(std::lround(ReasonNow(r, a_now)));
			}
		}
		return 0;
	}

	// les quatre sommes (affection, attirance, confiance, respect), chacune bornee a -100..100
	std::vector<std::int32_t> Opinion(RE::StaticFunctionTag*, RE::Actor* a_actor, float a_now)
	{
		std::vector<std::int32_t> out(4, 0);
		if (!a_actor) {
			return out;
		}
		std::scoped_lock lock(g_lock);
		MergeHeard(a_actor, a_now);  // 0.14.98
		const auto it = g_reasons.find(a_actor->GetFormID());
		if (it == g_reasons.end()) {
			return out;
		}
		float sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (const auto& r : it->second) {
			sum[r.axis & 3] += ReasonNow(r, a_now);
		}
		for (int i = 0; i < 4; ++i) {
			out[i] = std::clamp(static_cast<std::int32_t>(std::lround(sum[i])), -100, 100);
		}
		return out;
	}

	// les raisons les plus fortes aujourd'hui, a plat : type, valeur, axe, jours restants x 10 (-1 = pour toujours), puis la suivante
	std::vector<std::int32_t> TopReasons(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_count, float a_now)
	{
		std::vector<std::int32_t> out;
		if (!a_actor || a_count <= 0) {
			return out;
		}
		std::vector<std::pair<float, const Reason*>> live;
		std::scoped_lock lock(g_lock);
		MergeHeard(a_actor, a_now);  // 0.14.98
		const auto it = g_reasons.find(a_actor->GetFormID());
		if (it == g_reasons.end()) {
			return out;
		}
		DropExpired(it->second, a_now);
		for (const auto& r : it->second) {
			const float v = ReasonNow(r, a_now);
			if (std::lround(v) != 0) {
				live.emplace_back(v, &r);
			}
		}
		std::stable_sort(live.begin(), live.end(), [](const auto& a, const auto& b) { return std::abs(a.first) > std::abs(b.first); });
		for (const auto& [v, r] : live) {
			if (static_cast<std::int32_t>(out.size()) >= a_count * 4) {
				break;
			}
			out.push_back(r->type);
			out.push_back(static_cast<std::int32_t>(std::lround(v)));
			out.push_back(r->axis);
			out.push_back(r->end > 0.0f ? static_cast<std::int32_t>(std::ceil((r->end - a_now) * 10.0f)) : -1);
		}
		return out;
	}

	// ---------------------------------------------------------------- 0.14.97 : ce que les PNJ voient (Relations V2, etape 6, lot 1)
	// Sa demande : les crimes vus et les bonnes actions ; « pas surcharger ». Rien ne tourne en boucle : le jeu previent quand une
	// statistique suivie change (TESTrackedStatsEvent : « Murders », « Assaults », « Items Stolen »...). A ce moment seulement, on regarde
	// les acteurs deja charges autour du joueur (ProcessLists, 8 au plus, 2000 unites), et ceux qui le detectent sont des temoins.
	// Mode Revised seulement (cle du joueur « rel.revised »), option MCM « Reactions to what people see » (cle « rel.noReact »).
	// Jamais un enfant, un PNJ sans nom (base non unique), un mort, un ennemi.
	// Raisons : 50 meurtre vu (affection, -30 a chaque fois, jusqu'a -60, 30 jours), 51 meme fait sur la confiance (-20, jusqu'a -40),
	// 52 agression vue (-10, jusqu'a -30, 10 jours), 53 vol vu (-6, jusqu'a -20, 7 jours ; gardes x2 ; la Guilde des voleurs s'en moque),
	// 55 une bonne action vue (+6, jusqu'a +20, 10 jours ; la Confrerie noire s'en moque).

	float GameDays()
	{
		const auto cal = RE::Calendar::GetSingleton();
		return cal ? cal->GetCurrentGameTime() : 0.0f;
	}

	// une raison qui s'ajoute a celle d'aujourd'hui, bornee (cap negatif pour une perte)
	void AddBounded(RE::Actor* a_actor, std::int32_t a_type, std::int32_t a_axis, std::int32_t a_delta, std::int32_t a_cap, float a_days, float a_now)
	{
		std::int32_t v = ReasonValue(nullptr, a_actor, a_type, a_now) + a_delta;
		if (a_cap < 0) {
			v = (std::max)(v, a_cap);
		} else {
			v = (std::min)(v, a_cap);
		}
		AddReason(nullptr, a_actor, a_type, a_axis, v, a_days, true, 0, a_now);
	}

	bool InFaction(RE::Actor* a_actor, RE::FormID a_faction)
	{
		const auto f = RE::TESForm::LookupByID<RE::TESFaction>(a_faction);
		return f && a_actor->IsInFaction(f);
	}

	// 0.14.98 : ce que a_who a vu ou vecu se sait chez ceux que le jeu lie a lui (ami et mieux, ou de la famille : un type d'association)
	void SpreadFrom(RE::Actor* a_who, std::int32_t a_type, std::int32_t a_axis, std::int32_t a_value, float a_days, float a_now,
		const std::vector<RE::FormID>& a_skipBases)
	{
		const auto base = a_who ? a_who->GetActorBase() : nullptr;
		if (!base || !base->relationships) {
			return;
		}
		int told = 0;
		for (const auto rel : *base->relationships) {
			if (!rel || told >= 6) {
				continue;
			}
			const auto level = rel->level.get();
			const bool close = level == RE::BGSRelationship::RELATIONSHIP_LEVEL::kLover || level == RE::BGSRelationship::RELATIONSHIP_LEVEL::kAlly ||
			                   level == RE::BGSRelationship::RELATIONSHIP_LEVEL::kConfidant || level == RE::BGSRelationship::RELATIONSHIP_LEVEL::kFriend;
			if (!close && !rel->assocType) {
				continue;
			}
			RE::TESNPC* other = rel->npc1 == base ? rel->npc2 : rel->npc1;
			if (!other || other == base || (other->race && other->race->IsChildRace()) || std::find(a_skipBases.begin(), a_skipBases.end(), other->GetFormID()) != a_skipBases.end()) {
				continue;
			}
			Reason r;
			r.type = static_cast<std::uint16_t>(a_type);
			r.axis = static_cast<std::uint8_t>(a_axis);
			r.fade = true;
			r.value = static_cast<std::int16_t>(std::clamp(a_value, -100, 100));
			r.start = a_now;
			r.end = a_now + a_days;
			std::scoped_lock lock(g_lock);
			auto& list = g_heard[other->GetFormID()];
			const auto it = std::find_if(list.begin(), list.end(), [a_type](const Reason& x) { return x.type == a_type; });
			if (it != list.end()) {
				if (std::abs(r.value) >= std::abs(it->value)) {
					*it = r;
				}
			} else if (list.size() < 8) {
				list.push_back(r);
			}
			++told;
		}
	}

	// Papyrus (AML_Arc) : ce qui est arrive a cette personne se sait chez ses proches
	void SpreadWord(RE::StaticFunctionTag*, RE::Actor* a_actor, std::int32_t a_type, std::int32_t a_axis, std::int32_t a_value, float a_days, float a_now)
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!a_actor || !player || GetValue(nullptr, player, "rel.noWord", 0.0f) == 1.0f) {
			return;
		}
		SpreadFrom(a_actor, a_type, a_axis, a_value, a_days, a_now, {});
	}

	// ce que les gens autour ont vu : kind 1 meurtre, 2 agression, 3 vol, 4 bonne action, 5 dragon, 6 quete daedrique (fil principal)
	void SeeAct(int kind, const std::string& stat)
	{
		{
			const auto player = RE::PlayerCharacter::GetSingleton();
			if (!player || GetValue(nullptr, player, "rel.revised", 0.0f) != 1.0f || GetValue(nullptr, player, "rel.noReact", 0.0f) == 1.0f) {
				logger::info("temoins : {} ({}) ignore (mode Classic ou option Reactions coupee)", stat, kind);
				return;
			}
			const auto lists = RE::ProcessLists::GetSingleton();
			if (!lists) {
				return;
			}
			const float now = GameDays();
			const bool word = GetValue(nullptr, player, "rel.noWord", 0.0f) != 1.0f;  // 0.14.98, MCM "Word gets around"
			int seen = 0;
			std::string first;
			std::vector<RE::Actor*> witnesses;
			std::vector<RE::FormID> witnessBases;
			// 0.14.100 : un crime rend ses temoins hostiles avant que le jeu ne compte la statistique ; pour un meurtre, une agression
			// ou un vol, l'hostilite n'ecarte donc plus personne (tuer un ennemi n'est pas un meurtre pour le jeu : rien a craindre).
			const bool crime = kind == 1 || kind == 2 || kind == 3;
			int nearby = 0, noName = 0, hostile = 0, blind = 0;  // pour le journal : pourquoi les gens proches ne comptent pas
			for (auto& handle : lists->highActorHandles) {
				if (seen >= 8) {
					break;
				}
				const auto ptr = handle.get();
				RE::Actor* a = ptr.get();
				if (!a || a == player || a->IsDead() || a->IsChild() || !a->Is3DLoaded()) {
					continue;
				}
				const float maxDist = kind == 6 ? 4000.0f : 2000.0f;
				if (a->GetPosition().GetDistance(player->GetPosition()) > maxDist) {
					continue;
				}
				++nearby;
				const auto base = a->GetActorBase();
				if (!base || !base->IsUnique()) {
					++noName;
					continue;
				}
				if (!crime && a->IsHostileToActor(player)) {
					++hostile;
					continue;
				}
				if (kind != 6 && a->RequestDetectionLevel(player) <= 0) {
					++blind;
					continue;
				}
				const bool guard = a->IsGuard();
				if (kind == 1) {
					if (InFaction(a, 0x1BDB3)) {  // DarkBrotherhoodFaction
						continue;
					}
					AddBounded(a, 50, 0, -30, -60, 30.0f, now);
					AddBounded(a, 51, 2, -20, -40, 30.0f, now);
				} else if (kind == 2) {
					AddBounded(a, 52, 0, -10, -30, 10.0f, now);
				} else if (kind == 3) {
					if (InFaction(a, 0x29DA9)) {  // ThievesGuildFaction
						continue;
					}
					AddBounded(a, 53, 0, guard ? -12 : -6, -20, 7.0f, now);
				} else if (kind == 4) {
					if (InFaction(a, 0x1BDB3)) {
						continue;
					}
					AddBounded(a, 55, 0, 6, 20, 10.0f, now);
				} else if (kind == 5) {
					AddBounded(a, 56, 3, 10, 30, 30.0f, now);  // respect
				} else {
					if (!InFaction(a, 0x5159A) && !InFaction(a, 0xB3292)) {  // JobPriestFaction, VigilantOfStendarrFaction
						continue;
					}
					AddBounded(a, 57, 3, -15, -30, 30.0f, now);
					AddBounded(a, 58, 0, -10, -20, 30.0f, now);
				}
				witnesses.push_back(a);
				if (const auto wb = a->GetActorBase()) {
					witnessBases.push_back(wb->GetFormID());
				}
				++seen;
				// la notification nomme quelqu'un que Bonds connait deja (des valeurs gardees pour lui)
				if (first.empty()) {
					std::scoped_lock lock(g_lock);
					if (g_data.contains(a->GetFormID())) {
						first = a->GetDisplayFullName() ? a->GetDisplayFullName() : "";
					}
				}
			}
			// 0.14.98 : le bouche a oreille, pour les faits qui comptent (un meurtre, une bonne action, un dragon), plus faible
			if (word && (kind == 1 || kind == 4 || kind == 5)) {
				for (const auto w : witnesses) {
					if (kind == 1) {
						SpreadFrom(w, 60, 0, -12, 20.0f, now, witnessBases);
					} else if (kind == 4) {
						SpreadFrom(w, 61, 0, 3, 10.0f, now, witnessBases);
					} else {
						SpreadFrom(w, 62, 3, 5, 30.0f, now, witnessBases);
					}
				}
			}
			// 0.14.100 : une ligne a chaque fois, meme sans temoin, pour savoir si le jeu envoie bien la statistique
			logger::info("temoins : {} ({}) : {} proche(s), {} sans nom, {} hostile(s), {} ne te voyaient pas, {} temoin(s)", stat, kind, nearby, noName,
				hostile, blind, seen);
			if (seen > 0) {
				if (!first.empty()) {
					const std::string text = kind == 4 ? first + " saw you help." : (kind == 5 ? first + " saw you slay the dragon." : first + " saw what you did.");
					RE::SendHUDMessage::ShowHUDMessage(text.c_str());
				}
			}
		}
	}

	// les faits que le jeu annonce par ses statistiques suivies (vu en jeu le 30/11 : dragons ; faveurs avant)
	class WitnessSink : public RE::BSTEventSink<RE::TESTrackedStatsEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::TESTrackedStatsEvent* a_event, RE::BSTEventSource<RE::TESTrackedStatsEvent>*) override
		{
			if (!a_event) {
				return RE::BSEventNotifyControl::kContinue;
			}
			const std::string stat = a_event->stat.c_str() ? a_event->stat.c_str() : "";
			int kind = 0;
			if (stat == "Misc Objectives Completed") {
				kind = 4;  // les petites quetes du jeu : les faveurs rendues aux gens
			} else if (stat == "Dragon Souls Collected") {
				kind = 5;  // 0.14.98 : un dragon tue devant eux
			} else if (stat == "Daedric Quests Completed") {
				kind = 6;  // 0.14.98 : seuls les pretres et les Vigilants s'en offusquent
			} else if (stat == "Murders" || stat == "Assaults" || stat == "Items Stolen" || stat == "Pockets Picked" || stat == "Horses Stolen") {
				// 0.14.101 : le 30/11, un meurtre n'a rien envoye ici ; les crimes passent par CrimeWatch. Si cela arrive quand meme, on le note.
				logger::info("temoins : statistique {} recue (comptee par les crimes, pas ici)", stat);
			}
			if (kind != 0) {
				SeeAct(kind, stat);
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	WitnessSink g_witnessSink;

	// ---------------------------------------------------------------- 0.14.101 : les crimes, par le compteur du joueur
	// Le jeu n'envoie pas « Murders » par TESTrackedStatsEvent (journal du 30/11 : un meurtre, aucune ligne). Il tient en revanche, sur le
	// joueur, le nombre de ses crimes par sorte (crimeCounts : vol, vol a la tire, intrusion, agression, meurtre...), mis a jour quand un
	// temoin signale le crime. Rien ne tourne en boucle : quand le joueur frappe quelqu'un, tue quelqu'un ou prend un objet, on relit ce
	// compteur une fois, une seconde et demie plus tard (le temps que le crime soit signale), et seulement si aucune relecture n'attend deja.
	std::uint32_t   g_crimeSeen[RE::PackageNS::CRIME_TYPES::kTotal] = {};
	bool            g_crimeKnown = false;
	std::atomic_int g_crimeChecks{ 0 };  // relectures encore a faire (2 au plus : une tout de suite, une un peu plus tard)

	bool ReadCrimes(std::uint32_t (&a_out)[RE::PackageNS::CRIME_TYPES::kTotal])
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return false;
		}
		const auto& info = player->GetInfoRuntimeData();
		for (int i = 0; i < RE::PackageNS::CRIME_TYPES::kTotal; ++i) {
			a_out[i] = info.crimeCounts[i];
		}
		return true;
	}

	// au chargement d'une partie : le point de depart, pour ne pas compter les vieux crimes
	void ResetCrimes()
	{
		g_crimeKnown = ReadCrimes(g_crimeSeen);
		if (g_crimeKnown) {
			logger::info("temoins : crimes du joueur au chargement : vol {}, vol a la tire {}, agression {}, meurtre {}", g_crimeSeen[0], g_crimeSeen[1],
				g_crimeSeen[3], g_crimeSeen[4]);
		}
	}

	void CheckCrimes(const char* a_why)
	{
		std::uint32_t now[RE::PackageNS::CRIME_TYPES::kTotal] = {};
		if (!ReadCrimes(now)) {
			return;
		}
		if (!g_crimeKnown) {
			std::copy(std::begin(now), std::end(now), std::begin(g_crimeSeen));
			g_crimeKnown = true;
			return;
		}
		const auto grew = [&](int i) { return now[i] > g_crimeSeen[i]; };
		const bool murder = grew(RE::PackageNS::CRIME_TYPES::kMurder);
		const bool attack = grew(RE::PackageNS::CRIME_TYPES::kAttack);
		const bool steal = grew(RE::PackageNS::CRIME_TYPES::kSteal) || grew(RE::PackageNS::CRIME_TYPES::kPickpocket);
		if (murder || attack || steal) {
			logger::info("temoins : crime signale apres {} : vol {} -> {}, vol a la tire {} -> {}, agression {} -> {}, meurtre {} -> {}", a_why,
				g_crimeSeen[0], now[0], g_crimeSeen[1], now[1], g_crimeSeen[3], now[3], g_crimeSeen[4], now[4]);
		}
		std::copy(std::begin(now), std::end(now), std::begin(g_crimeSeen));
		// un meurtre commence souvent par des coups : seul le plus grave compte
		if (murder) {
			SeeAct(1, "Murder");
		} else if (attack) {
			SeeAct(2, "Assault");
		}
		if (steal) {
			SeeAct(3, "Theft");
		}
	}

	// relire le compteur un peu plus tard, depuis le fil principal ; jamais plus de deux relectures en attente
	void QueueCrimeCheck(const char* a_why)
	{
		if (g_crimeChecks.load() >= 2) {
			return;
		}
		g_crimeChecks.fetch_add(1);
		std::thread([a_why]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(1500));
			SKSE::GetTaskInterface()->AddTask([a_why]() {
				g_crimeChecks.fetch_sub(1);
				CheckCrimes(a_why);
			});
		}).detach();
	}

	class CrimeWatch :
		public RE::BSTEventSink<RE::TESHitEvent>,
		public RE::BSTEventSink<RE::TESDeathEvent>,
		public RE::BSTEventSink<RE::TESContainerChangedEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*) override
		{
			const auto player = RE::PlayerCharacter::GetSingleton();
			if (a_event && player && a_event->cause.get() == player && a_event->target && a_event->target.get() != player &&
				a_event->target->GetFormType() == RE::FormType::ActorCharacter) {
				QueueCrimeCheck("un coup");
			}
			return RE::BSEventNotifyControl::kContinue;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* a_event, RE::BSTEventSource<RE::TESDeathEvent>*) override
		{
			const auto player = RE::PlayerCharacter::GetSingleton();
			if (a_event && a_event->dead && player && a_event->actorKiller.get() == player) {
				QueueCrimeCheck("une mort");
			}
			return RE::BSEventNotifyControl::kContinue;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
		{
			const auto player = RE::PlayerCharacter::GetSingleton();
			if (a_event && player && a_event->newContainer == player->GetFormID()) {
				QueueCrimeCheck("un objet pris");
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	CrimeWatch g_crimeWatch;

	void RegisterWitness()
	{
		if (const auto holder = RE::ScriptEventSourceHolder::GetSingleton()) {
			holder->AddEventSink<RE::TESTrackedStatsEvent>(&g_witnessSink);
			holder->AddEventSink<RE::TESHitEvent>(&g_crimeWatch);
			holder->AddEventSink<RE::TESDeathEvent>(&g_crimeWatch);
			holder->AddEventSink<RE::TESContainerChangedEvent>(&g_crimeWatch);
			logger::info("temoins : a l'ecoute des statistiques du jeu et des crimes du joueur (0.14.101)");
		}
	}

	std::int32_t ReasonCount(RE::StaticFunctionTag*, RE::Actor* a_actor)
	{
		if (!a_actor) {
			return 0;
		}
		std::scoped_lock lock(g_lock);
		const auto it = g_reasons.find(a_actor->GetFormID());
		return it == g_reasons.end() ? 0 : static_cast<std::int32_t>(it->second.size());
	}

	RE::TESGlobal* RollGlobal(std::int32_t a_localId)
	{
		const auto data = RE::TESDataHandler::GetSingleton();
		return data ? data->LookupForm<RE::TESGlobal>(static_cast<RE::FormID>(a_localId), "BondsOfSkyrim.esp") : nullptr;
	}

	void SetRoll(RE::StaticFunctionTag*, std::int32_t a_localId, float a_value)
	{
		if (const auto global = RollGlobal(a_localId)) {
			global->value = a_value;
		}
	}

	float GetRoll(RE::StaticFunctionTag*, std::int32_t a_localId)
	{
		const auto global = RollGlobal(a_localId);
		return global ? global->value : 0.0f;
	}

	// ---------------------------------------------------------------- 0.14.28 : les lits d'une maison (Estate 0.5)
	// Un lit = un meuble dont le modele a le drapeau "Can sleep" (MNAM, bit 31) ; ses places = ses reperes actifs (bits 0-23 et 28).
	// Regle verifiee sur Skyrim.esm hors du jeu (work\diag_beds.py) : 142 lits a une place, 9 lits doubles.

	RE::TESFurniture* BedBase(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted()) {
			return nullptr;
		}
		const auto base = a_ref->GetBaseObject();
		const auto furniture = base ? base->As<RE::TESFurniture>() : nullptr;
		if (!furniture || !furniture->furnFlags.all(RE::TESFurniture::ActiveMarker::kCanSleep)) {
			return nullptr;
		}
		return furniture;
	}

	std::int32_t SleepSpots(RE::StaticFunctionTag*, RE::TESObjectREFR* a_ref)
	{
		const auto furniture = BedBase(a_ref);
		if (!furniture) {
			return 0;
		}
		const auto bits = furniture->furnFlags.underlying() & 0x10FFFFFFu;
		return (std::max)(1, static_cast<std::int32_t>(std::popcount(bits)));
	}

	// les lits de la piece ou se tient cette personne (une cellule interieure seulement), 128 au plus
	std::vector<RE::TESObjectREFR*> BedsHere(RE::StaticFunctionTag*, RE::Actor* a_who)
	{
		std::vector<RE::TESObjectREFR*> beds;
		const auto cell = a_who ? a_who->GetParentCell() : nullptr;
		if (!cell || !cell->IsInteriorCell()) {
			return beds;
		}
		cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			if (BedBase(a_ref)) {
				beds.push_back(a_ref);
			}
			return beds.size() < 128 ? RE::BSContainer::ForEachResult::kContinue : RE::BSContainer::ForEachResult::kStop;
		});
		logger::info("lits de {:08X} : {}", cell->GetFormID(), beds.size());
		return beds;
	}

	// ---------------------------------------------------------------- 0.14.32 : essai "Bless Home partout" (Estate 0.6)
	// Un lieu garde la liste de ses reperes types (LCSR : type, reference, cellule ; une reference d'interieur a la case 0x7FFF7FFF,
	// lu dans Breezehome et Riverwood Keep par work\diag_lcsr.py). La quete de planning de l'adoption remplit ses alias par ces types.
	// On ajoute nos reperes a cette liste ; elle n'est pas sauvegardee : Estate les redonne a chaque chargement.
	bool AddLocationRef(RE::StaticFunctionTag*, RE::BGSLocation* a_loc, RE::TESObjectREFR* a_ref, RE::BGSLocationRefType* a_type)
	{
		if (!a_loc || !a_ref || !a_type) {
			return false;
		}
		const auto cell = a_ref->GetParentCell();
		if (!cell) {
			return false;
		}
		const auto id = a_ref->GetFormID();
		for (auto& special : a_loc->specialRefs) {
			if (special.refData.refID == id) {
				special.type = a_type;
				return true;
			}
		}
		RE::SpecialRefData data{};
		data.type = a_type;
		data.refData.refID = id;
		if (cell->IsInteriorCell()) {
			data.refData.parentSpaceID = cell->GetFormID();
			data.refData.cellKey.raw = 0x7FFF7FFF;
		} else {
			const auto world = a_ref->GetWorldspace();
			data.refData.parentSpaceID = world ? world->GetFormID() : 0;
			const auto coords = cell->GetCoordinates();
			data.refData.cellKey.xy.first = coords ? static_cast<std::int16_t>(coords->cellY) : 0;
			data.refData.cellKey.xy.second = coords ? static_cast<std::int16_t>(coords->cellX) : 0;
		}
		a_loc->specialRefs.push_back(data);
		logger::info("lieu {:08X} : repere {:08X} type {:08X} ajoute", a_loc->GetFormID(), id, a_type->GetFormID());
		return true;
	}

	RE::BGSLocation* ParentLocation(RE::StaticFunctionTag*, RE::BGSLocation* a_loc)
	{
		return a_loc ? a_loc->parentLoc : nullptr;
	}

	// ---------------------------------------------------------------- 0.14.50 : le scan d'une maison (Estate 0.10)
	// Ce qu'une piece offre a un foyer, reconnu par les mots-cles et les drapeaux du meuble (regle lue dans Skyrim.esm et HearthFires.esm
	// par work\diag_furniture_kinds.py) : 1 cuisine (marmite, broche, four), 2 siege, 3 bureau ou comptoir, 4 etabli, 5 billot a bois,
	// 6 repere d'animation (balai...), 7 porte qui mene ailleurs. 0 = rien de cela. Jamais un lit.
	std::int32_t SpotKind(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted()) {
			return 0;
		}
		const auto base = a_ref->GetBaseObject();
		if (!base) {
			return 0;
		}
		if (base->Is(RE::FormType::Door)) {
			const auto tele = a_ref->extraList.GetByType<RE::ExtraTeleport>();
			return tele && tele->teleportData && tele->teleportData->linkedDoor.get() ? 7 : 0;
		}
		if (base->Is(RE::FormType::IdleMarker)) {
			return 6;
		}
		const auto f = base->As<RE::TESFurniture>();
		if (!f || f->furnFlags.all(RE::TESFurniture::ActiveMarker::kCanSleep)) {
			return 0;
		}
		const auto has = [f](std::string_view a_word) { return f->HasKeywordString(a_word); };
		if (has("CraftingCookpot") || has("BYOHCraftingOven") || has("isCraftingOven")) {
			return 1;
		}
		if (has("FurnitureWoodChoppingBlock")) {
			return 5;
		}
		if (has("isWritingChair") || has("isWritingTable") || has("FurnitureCounterLeanMarker") || has("isHadvarWriteLedger")) {
			return 3;
		}
		if (has("BYOHCarpenterTable") || has("BYOHBuildingDrafting") || has("BYOHBuildingTrophyBase1") || has("BYOHBuildingTrophyBase2")) {
			return 0;  // les etablis de construction de Hearthfire
		}
		using Bench = RE::TESFurniture::WorkBenchData::BenchType;
		const auto bench = f->workBenchData.benchType.get();
		if (bench == Bench::kSmithingWeapon || bench == Bench::kSmithingArmor || bench == Bench::kEnchanting || bench == Bench::kAlchemy ||
			has("CraftingSmithingForge") || has("CraftingTanningRack") || has("CraftingSmelter")) {
			return 4;
		}
		if (bench != Bench::kNone) {
			return 0;
		}
		if (f->furnFlags.all(RE::TESFurniture::ActiveMarker::kCanSit) && !has("FurnitureSpecial") && !has("FurnitureForce3rdPerson")) {
			return 2;
		}
		return 0;
	}

	// ce que la piece (ou la case du dehors) ou se tient cette personne offre, pour une sorte donnee ; 64 au plus
	std::vector<RE::TESObjectREFR*> SpotsHere(RE::StaticFunctionTag*, RE::Actor* a_who, std::int32_t a_kind)
	{
		std::vector<RE::TESObjectREFR*> spots;
		const auto cell = a_who ? a_who->GetParentCell() : nullptr;
		if (!cell || a_kind < 1 || a_kind > 7) {
			return spots;
		}
		cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
			if (SpotKind(a_ref) == a_kind) {
				spots.push_back(a_ref);
			}
			return spots.size() < 64 ? RE::BSContainer::ForEachResult::kContinue : RE::BSContainer::ForEachResult::kStop;
		});
		logger::info("scan de {:08X}, sorte {} : {}", cell->GetFormID(), a_kind, spots.size());
		return spots;
	}

	RE::DoorTeleportData* TeleportOf(RE::TESObjectREFR* a_door)
	{
		if (!a_door) {
			return nullptr;
		}
		const auto tele = a_door->extraList.GetByType<RE::ExtraTeleport>();
		return tele ? tele->teleportData : nullptr;
	}

	// la porte de l'autre cote d'une porte qui mene ailleurs
	RE::TESObjectREFR* DoorOther(RE::StaticFunctionTag*, RE::TESObjectREFR* a_door)
	{
		const auto data = TeleportOf(a_door);
		return data ? data->linkedDoor.get().get() : nullptr;
	}

	// ou l'on arrive en passant cette porte : x, y, z, angle (degres) ; vide si ce n'est pas une porte qui mene ailleurs
	std::vector<float> DoorArrival(RE::StaticFunctionTag*, RE::TESObjectREFR* a_door)
	{
		std::vector<float> out;
		if (const auto data = TeleportOf(a_door)) {
			out.push_back(data->position.x);
			out.push_back(data->position.y);
			out.push_back(data->position.z);
			out.push_back(data->rotation.z * 57.29578f);
		}
		return out;
	}

	// ---------------------------------------------------------------- 0.14.74 : les maisons de mod sans lieu (Estate 0.16, Household Locations.esp)
	// Une piece d'interieur garde son lieu (XLCN) dans sa liste de donnees (ExtraLocation). Sans lieu, le jeu met le joueur dans celui de la
	// region et l'adoption ne peut pas s'en servir. Estate donne un lieu de sa reserve aux pieces de la maison, trouvees par leurs portes.
	// Rien de cela n'est sauvegarde par le jeu : Estate le redonne a chaque chargement.

	std::int32_t HouseLocVersion(RE::StaticFunctionTag*)
	{
		return 1;
	}

	RE::BGSLocation* CellOwnLocation(RE::StaticFunctionTag*, RE::TESObjectCELL* a_cell)
	{
		if (!a_cell) {
			return nullptr;
		}
		const auto x = a_cell->extraList.GetByType<RE::ExtraLocation>();
		return x ? x->location : nullptr;
	}

	bool SetCellLocation(RE::StaticFunctionTag*, RE::TESObjectCELL* a_cell, RE::BGSLocation* a_loc)
	{
		if (!a_cell || !a_cell->IsInteriorCell() || !a_loc) {
			return false;
		}
		if (const auto x = a_cell->extraList.GetByType<RE::ExtraLocation>()) {
			x->location = a_loc;
		} else {
			const auto n = RE::BSExtraData::Create<RE::ExtraLocation>();
			if (!n) {
				return false;
			}
			n->location = a_loc;
			a_cell->extraList.Add(n);
		}
		const auto check = a_cell->GetLocation();
		logger::info("piece {:08X} : lieu {:08X} donne (le jeu lit {:08X})", a_cell->GetFormID(), a_loc->GetFormID(), check ? check->GetFormID() : 0);
		return true;
	}

	// le plugin qui a cree cette piece ("" sans piece)
	// 0.14.171: the flag Papyrus can set (Cell.SetPublic) but not read: AMLF_Guide gives it back as it was
	bool CellPublic(RE::StaticFunctionTag*, RE::TESObjectCELL* a_cell)
	{
		return !a_cell || a_cell->cellFlags.any(RE::TESObjectCELL::Flag::kPublicArea);
	}

	RE::BSFixedString CellPlugin(RE::StaticFunctionTag*, RE::TESObjectCELL* a_cell)
	{
		const auto file = a_cell ? a_cell->GetFile(0) : nullptr;
		return file ? RE::BSFixedString(file->GetFilename()) : RE::BSFixedString("");
	}

	bool SetParentLocation(RE::StaticFunctionTag*, RE::BGSLocation* a_loc, RE::BGSLocation* a_parent)
	{
		if (!a_loc || a_loc == a_parent) {
			return false;
		}
		for (auto p = a_parent; p; p = p->parentLoc) {
			if (p == a_loc) {
				return false;  // jamais une boucle
			}
		}
		a_loc->parentLoc = a_parent;
		logger::info("lieu {:08X} : maintenant sous {:08X}", a_loc->GetFormID(), a_parent ? a_parent->GetFormID() : 0);
		return true;
	}

	bool SetLocationName(RE::StaticFunctionTag*, RE::BGSLocation* a_loc, RE::BSFixedString a_name)
	{
		if (!a_loc || a_name.empty()) {
			return false;
		}
		a_loc->fullName = a_name;
		return true;
	}

	// les portes qui menent ailleurs (references permanentes, connues des le chargement) : piece -> pieces, piece -> portes du dehors
	struct DoorGraph
	{
		std::unordered_map<RE::FormID, std::vector<RE::FormID>>          rooms;
		std::unordered_map<RE::FormID, std::vector<RE::TESObjectREFR*>> exits;
	};

	const DoorGraph& Doors()
	{
		static DoorGraph graph;
		static std::once_flag once;
		std::call_once(once, [] {
			std::size_t n = 0;
			const auto [map, lock] = RE::TESForm::GetAllForms();
			RE::BSReadLockGuard guard{ lock };
			for (const auto& [id, form] : *map) {
				const auto ref = form ? form->AsReference() : nullptr;
				const auto base = ref ? ref->GetBaseObject() : nullptr;
				if (!base || !base->Is(RE::FormType::Door)) {
					continue;
				}
				const auto data = TeleportOf(ref);
				const auto other = data ? data->linkedDoor.get() : nullptr;
				const auto here = ref->GetParentCell();
				const auto there = other ? other->GetParentCell() : nullptr;
				if (!here || !there || !here->IsInteriorCell()) {
					continue;
				}
				if (there->IsInteriorCell()) {
					if (there != here) {
						graph.rooms[here->GetFormID()].push_back(there->GetFormID());
					}
				} else {
					graph.exits[here->GetFormID()].push_back(other.get());
				}
				++n;
			}
			logger::info("portes d'interieur : {} ({} pieces)", n, graph.rooms.size() + graph.exits.size());
		});
		return graph;
	}

	// les pieces de la maison : celles qu'on atteint par des portes depuis cette piece, du meme plugin, sans passer dehors ; 128 au plus
	std::vector<RE::TESObjectCELL*> RoomsFrom(RE::TESObjectCELL* a_start)
	{
		std::vector<RE::TESObjectCELL*> out;
		if (!a_start || !a_start->IsInteriorCell()) {
			return out;
		}
		const auto file = a_start->GetFile(0);
		const auto& graph = Doors();
		std::unordered_set<RE::FormID> seen{ a_start->GetFormID() };
		out.push_back(a_start);
		for (std::size_t i = 0; i < out.size() && out.size() < 128; ++i) {
			const auto it = graph.rooms.find(out[i]->GetFormID());
			if (it == graph.rooms.end()) {
				continue;
			}
			for (const auto id : it->second) {
				if (!seen.insert(id).second) {
					continue;
				}
				const auto cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(id);
				if (cell && cell->IsInteriorCell() && cell->GetFile(0) == file && out.size() < 128) {
					out.push_back(cell);
				}
			}
		}
		return out;
	}

	std::vector<RE::TESObjectCELL*> HouseRooms(RE::StaticFunctionTag*, RE::TESObjectCELL* a_start)
	{
		auto out = RoomsFrom(a_start);
		logger::info("maison de {:08X} : {} piece(s)", a_start ? a_start->GetFormID() : 0, out.size());
		return out;
	}

	RE::BGSLocation* HoldAbove(RE::BGSLocation* a_loc)
	{
		int depth = 0;
		for (auto p = a_loc; p && depth < 16; p = p->parentLoc, ++depth) {
			if (p->HasKeywordString("LocTypeHold")) {
				return p;
			}
		}
		return nullptr;
	}

	// la region de la maison : le lieu le plus proche de sa porte du dehors (repere de carte des villes, villages, donjons...) et la region
	// au-dessus ; s'il n'y a pas de region (Solstheim), ce lieu lui-meme. None si la maison n'a aucune porte vers dehors.
	RE::BGSLocation* HoldOfHouse(RE::StaticFunctionTag*, RE::TESObjectCELL* a_start)
	{
		const auto& graph = Doors();
		RE::TESObjectREFR* exit = nullptr;
		for (const auto room : RoomsFrom(a_start)) {
			const auto it = graph.exits.find(room->GetFormID());
			if (it != graph.exits.end() && !it->second.empty()) {
				exit = it->second.front();
				break;
			}
		}
		if (!exit) {
			logger::info("maison de {:08X} : aucune porte vers dehors", a_start ? a_start->GetFormID() : 0);
			return nullptr;
		}
		const auto world = exit->GetWorldspace();
		const auto pos = exit->GetPosition();
		RE::BGSLocation* best = nullptr;
		RE::BGSLocation* bestAny = nullptr;
		float bestDist = 0.0f, bestAnyDist = 0.0f;
		for (const auto loc : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::BGSLocation>()) {
			const auto marker = loc ? loc->worldLocMarker.get() : nullptr;
			if (!marker || marker->GetWorldspace() != world) {
				continue;
			}
			const float d = marker->GetPosition().GetDistance(pos);
			if (HoldAbove(loc) && (!best || d < bestDist)) {
				best = loc;
				bestDist = d;
			}
			if (!bestAny || d < bestAnyDist) {
				bestAny = loc;
				bestAnyDist = d;
			}
		}
		const auto hold = best ? HoldAbove(best) : bestAny;
		logger::info("maison de {:08X} : porte {:08X}, lieu le plus proche {:08X} a {:.0f}, region {:08X}", a_start->GetFormID(), exit->GetFormID(),
			best ? best->GetFormID() : 0, bestDist, hold ? hold->GetFormID() : 0);
		return hold;
	}

	// ---------------------------------------------------------------- 0.14.77 : les sujets du menu, calcules ici
	// Un joueur (27/11) : 15 s avant le menu sur une liste chargee en scripts. Papyrus ne recoit qu'un petit budget de temps par image,
	// partage entre tous les mods ; Prepare lisait ~50 valeurs de la table pour chacun des 86 sujets. Ici le meme calcul, ligne pour
	// ligne (AML_Interact : Prepare, Offered, SkillGate, HasAccess, AccessName, WhyNot, ChanceOf, RepsToday, MenuText), sur la table lue
	// dans SKSE\Plugins\BondsOfSkyrim_Table.txt (ecrite depuis AML_Table.psc par work\table_to_tsv.py : les memes valeurs que Papyrus).
	// Papyrus garde Snapshot (ce qu'il sait de la personne) et FavorWhy (les quetes des faveurs) et nous les passe.

	struct TableField
	{
		std::string fallback;
		std::unordered_map<int, std::string> values;
	};
	struct Table
	{
		bool ok = false;
		int count = 0;
		std::unordered_map<std::string, TableField> fields;
		std::unordered_map<long long, int> taste;
	} g_table;

	void LoadTable()
	{
		std::ifstream in("Data/SKSE/Plugins/BondsOfSkyrim_Table.txt");
		if (!in) {
			logger::warn("table des sujets absente : le menu les calcule en Papyrus");
			return;
		}
		std::string line;
		while (std::getline(in, line)) {
			std::vector<std::string> f;
			std::size_t p = 0, q;
			while ((q = line.find('\t', p)) != std::string::npos) {
				f.push_back(line.substr(p, q - p));
				p = q + 1;
			}
			f.push_back(line.substr(p));
			if (f.size() >= 3 && f[0] == "C" && f[1] == "Count") {
				g_table.count = std::atoi(f[2].c_str());
			} else if (f.size() >= 4 && f[0] == "D") {
				g_table.fields[f[1]].fallback = f[3];
			} else if (f.size() >= 4 && f[0] == "F") {
				g_table.fields[f[1]].values[std::atoi(f[2].c_str())] = f[3];
			} else if (f.size() >= 4 && f[0] == "T") {
				g_table.taste[(static_cast<long long>(std::atoll(f[1].c_str())) << 16) | std::atoi(f[2].c_str())] = std::atoi(f[3].c_str());
			}
		}
		g_table.ok = g_table.count > 0 && !g_table.fields.empty();
		logger::info("table des sujets : {} sujets, {} champs", g_table.count, g_table.fields.size());
	}

	const std::string& TS(const char* a_name, int i)
	{
		static const std::string empty;
		const auto it = g_table.fields.find(a_name);
		if (it == g_table.fields.end()) {
			return empty;
		}
		const auto jt = it->second.values.find(i);
		return jt == it->second.values.end() ? it->second.fallback : jt->second;
	}
	int TI(const char* a_name, int i) { return std::atoi(TS(a_name, i).c_str()); }
	bool TB(const char* a_name, int i) { return TI(a_name, i) != 0; }
	float TF(const char* a_name, int i) { return static_cast<float>(std::atof(TS(a_name, i).c_str())); }

	float Val(RE::Actor* a_actor, std::string a_key, float a_default)
	{
		return GetValue(nullptr, a_actor, std::move(a_key), a_default);
	}

	// what Papyrus knew of the person (Snapshot): the same order in AML_Interact.NativeSnapshot
	enum SnapInt { kFriend, kRomance, kAccessBonus, kSpeechSkill, kRenown, kNpcSpeech, kMood, kRep, kTrust, kAdmire, kSpeech, kRomantic, kWed,
		kLike, kDislike, kGold, kBaseId, kCanRomance, kGrownChild, kIsFollower, kCanSettle, kHasHome, kSpouse, kHurt, kMeanOn, kInterior, kLover,
		kAtPost, kSlotTaken, kInfamous, kPregnancyMod, kRelRank4, kHim, kOutdoorOk, kSnapInts };  // 0.14.165: kOutdoorOk

	struct Prepared
	{
		RE::FormID actor = 0;
		std::vector<char> offered;
		std::vector<std::string> reasons;
		std::vector<std::int32_t> chances;
	} g_prep;

	std::string FriendTier(int f) { return f < 25 ? "Hostile" : f < 45 ? "Cold" : f < 55 ? "Neutral" : f < 70 ? "Acquaintance" : f < 85 ? "Friend" : "Close"; }
	std::string RomanceTier(int r) { return r < 15 ? "None" : r < 40 ? "Interest" : r < 70 ? "Attraction" : "In love"; }
	std::string RenownName(int r) { return r >= 3 ? "A legend" : r == 2 ? "Renowned" : r == 1 ? "Known" : "Unknown"; }
	std::string FriendNeed(int v) { return (v == 0 || v == 25 || v == 45 || v == 55 || v == 70 || v == 85) ? FriendTier(v) : "friendship " + std::to_string(v); }
	std::string RomanceNeed(int v) { return (v == 0 || v == 15 || v == 40 || v == 70) ? RomanceTier(v) : "romance " + std::to_string(v); }

	std::string Swap(std::string s, const std::string& a, const std::string& b)
	{
		std::string out;
		std::size_t p = 0, q;
		std::string low = s, la = a;
		std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		std::transform(la.begin(), la.end(), la.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		int guard = 0;                                               // as AML_Interact.Swap: 8 at most
		while (guard < 8 && (q = low.find(la, p)) != std::string::npos) {
			out += s.substr(p, q - p) + b;
			p = q + a.size();
			++guard;
		}
		return out + s.substr(p);
	}
	std::string ForHim(std::string t)
	{
		t = Swap(Swap(t, " her ", " him "), " she ", " he ");
		if (t.size() >= 4) {
			std::string end = t.substr(t.size() - 4);
			std::transform(end.begin(), end.end(), end.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (end == " her") {
				t = t.substr(0, t.size() - 4) + " him";
			}
		}
		return t;
	}

	std::vector<std::string> PrepareSubjects(RE::StaticFunctionTag*, RE::Actor* a_actor, std::vector<std::int32_t> S, std::vector<std::string> W,
		std::vector<float> Fl, std::vector<std::int32_t> Ctx, std::vector<std::string> Favor)
	{
		std::vector<std::string> reasons;
		const int n = g_table.count;
		if (!g_table.ok || !a_actor || S.size() < kSnapInts || W.size() < 3 || Fl.size() < 2) {
			return reasons;
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		const float now = Fl[0], away = Fl[1];
		const std::string& npcWhy = W[0];
		const std::string& romanceWhy = W[1];
		const std::string& marryWhy = W[2];
		auto ctxOn = [&](int c) { return c >= 0 && c < static_cast<int>(Ctx.size()) && Ctx[c] != 0; };
		static std::mt19937 rng{ std::random_device{}() };
		auto roll = [&]() { return std::uniform_int_distribution<int>(1, 100)(rng); };
		auto done = [&](int i) {
			if (Val(a_actor, "done." + TS("Id", i), 0.0f) == 1.0f) {
				return true;
			}
			const int g = TI("DoneGlobalId", i);
			const auto global = g ? RollGlobal(g) : nullptr;
			return global && global->value == 1.0f;
		};
		auto offered = [&](int i) {
			if (TB("Romantic", i) && !S[kCanRomance]) return false;
			if (S[kGrownChild] && TI("Scene", i) >= 0) return false;
			const int c = TI("Context", i);
			if (c >= 0 && !ctxOn(c) && TI("ContextFactionId", c) != 0) return false;
			if (TI("MaxFriend", i) > 0 && S[kFriend] > TI("MaxFriend", i)) return false;
			if (TB("Recruit", i) && S[kIsFollower]) return false;
			if (TB("LiveHere", i) && (!S[kCanSettle] || S[kHasHome])) return false;
			if (TB("MoveOut", i) && !S[kHasHome]) return false;
			if (TB("SpouseOnly", i) && !S[kSpouse]) return false;
			if (TI("MinAwayDays", i) > 0 && away < static_cast<float>(TI("MinAwayDays", i))) return false;
			if (TB("NeedHurt", i) && !S[kHurt]) return false;
			const int d = TI("Divorce", i);
			if (d > 0) {
				const bool asked = now < Val(a_actor, "divorceAsked", 0.0f);
				if (!S[kSpouse] || (d == 1 && asked) || (d > 1 && !asked)) return false;
			}
			const int forNpc = TI("ForNpc", i);
			if (forNpc != 0 && forNpc != S[kBaseId]) return false;
			const int rival = TI("RivalOf", i);
			if (rival != 0 && Val(player, "lover." + std::to_string(rival), 0.0f) != 1.0f) return false;
			if ((TB("Favor", i) || rival != 0) && done(i)) return false;
			return true;
		};
		auto hasAccess = [&](int i) {
			const int minRomance = TI("MinRomance", i);
			return S[kFriend] + S[kAccessBonus] >= TI("MinFriend", i) || (minRomance > 0 && S[kRomance] + S[kAccessBonus] / 2 >= minRomance);
		};
		auto accessName = [&](int i) {
			const int mf = TI("MinFriend", i), mr = TI("MinRomance", i);
			if (mf > 100) return RomanceNeed(mr);
			if (mr > 0) return FriendNeed(mf) + " or " + RomanceNeed(mr);
			return FriendNeed(mf);
		};
		auto skillGate = [&](int i) -> std::string {
			if (TB("Fertility", i) && !S[kPregnancyMod]) return "Needs Fertility Mode or Beeing Female.";
			if (S[kSpeechSkill] < TI("MinSpeech", i)) return "Speech " + std::to_string(TI("MinSpeech", i)) + " needed.";
			if (S[kRenown] < TI("MinRenown", i)) return "You must be " + RenownName(TI("MinRenown", i)) + ".";
			return "";
		};
		auto whyNot = [&](int i) -> std::string {
			if (!npcWhy.empty()) return npcWhy;
			if (TB("Romantic", i) && !romanceWhy.empty()) return romanceWhy;
			if ((TB("Mean", i) || TB("Threat", i)) && !S[kMeanOn]) return "turn on Mean interactions in the MCM.";
			const int place = TI("Context", i);
			if (place >= 0 && !ctxOn(place)) return "only at an inn.";
			if (i < static_cast<int>(Favor.size()) && !Favor[i].empty()) return Favor[i];
			// 0.14.165: the nights (36, 37) outdoors too between lovers when nobody is near (AML_Interact.PrivateHere); moving in (39) stays indoors
			// 0.14.166: for the nights, kOutdoorOk says it all (indoors: your home or theirs, or nobody near; outdoors: lovers, nobody near)
			if (i == 36 || i == 37) {
				if (!S[kOutdoorOk]) return "somewhere more private, perhaps.";
			} else if (TB("NeedsInterior", i) && !S[kInterior]) return "somewhere more private, perhaps.";
			if (S[kGold] < TI("Gold", i)) return "you need " + std::to_string(TI("Gold", i)) + " gold.";
			if (!hasAccess(i)) return "not close enough yet (" + accessName(i) + " needed).";
			if (TI("Breakup", i) > 0 && (S[kSpouse] || S[kRelRank4])) return "you are married: see Married Life to end your marriage.";
			if (TB("LoverOnly", i) && !S[kLover]) return "lovers only: spend the night together first.";
			if (TB("Marry", i) && !marryWhy.empty()) return marryWhy;
			if (TB("Recruit", i) && S[kAtPost]) return "cannot leave their post.";
			if (TB("Recruit", i) && S[kSlotTaken]) return "you already travel with someone.";
			if (S[kFriend] < TI("Bond", i) && !S[kLover]) return "only for a " + FriendTier(TI("Bond", i)) + " or a lover.";
			return "";
		};
		auto chanceOf = [&](int i, int reps) -> int {
			if (TB("Mean", i) || TB("Brawl", i) || TB("Favor", i) || TI("Breakup", i) > 0 || TI("Divorce", i) > 0) return 100;
			if (TB("Persuade", i)) {
				int yes = TI("BaseChance", i) + (S[kSpeechSkill] - S[kNpcSpeech]) / 2 + (S[kFriend] - 50) / 4 + S[kRomance] / 5 + S[kRenown] * 4 + S[kMood] + S[kRep] + S[kTrust] + S[kAdmire];
				if (S[kLover]) yes += 10;
				if (S[kInfamous]) yes -= 15;
				return std::clamp(yes, 5, 85);
			}
			if (TB("Threat", i)) {
				int fear = TI("BaseChance", i) + (S[kSpeechSkill] - S[kNpcSpeech]) / 2 + S[kRenown] * 5;
				if (S[kInfamous]) fear += 15;
				return std::clamp(fear, 5, 95);
			}
			int chance = TI("BaseChance", i) + (S[kFriend] - 50) / 2 - 15 * reps + S[kMood] + S[kSpeech] + S[kRenown] * 3 + S[kRep] / 2 + S[kTrust] + S[kAdmire];
			if (S[kInfamous]) chance -= 10;
			if (TB("Romantic", i)) chance += S[kRomance] / 4 + S[kRomantic] + S[kWed];
			const auto t = g_table.taste.find((static_cast<long long>(S[kBaseId]) << 16) | i);
			if (t != g_table.taste.end()) chance += t->second;
			const int kind = TI("CategoryIndex", i);
			if (kind == S[kLike]) chance += 15;
			else if (kind == S[kDislike]) chance -= 10;
			return std::clamp(chance, 5, 95);
		};
		g_prep = Prepared{};
		g_prep.actor = a_actor->GetFormID();
		g_prep.offered.assign(n, 0);
		g_prep.reasons.assign(n, "");
		g_prep.chances.assign(n, 0);
		for (int i = 0; i < n; ++i) {
			float outcome = 3.0f;
			if (offered(i)) {
				g_prep.offered[i] = 1;
				const std::string gate = skillGate(i);
				if (!gate.empty()) {
					g_prep.reasons[i] = gate;
				} else if (TB("Hidden", i) && !hasAccess(i)) {
					g_prep.reasons[i] = "Reach " + accessName(i) + ".";
				} else {
					std::string why = whyNot(i);
					const std::string id = TS("Id", i);
					if (why.empty()) {
						const float ready = Val(a_actor, "ready." + id, 0.0f);
						if (now < ready) {
							why = "not again so soon (" + std::to_string(static_cast<int>(std::ceil((ready - now) * 1440.0f))) + " min).";
						}
					}
					if (!why.empty()) {
						g_prep.reasons[i] = why;
						outcome = 0.0f;
					} else {
						int reps = 0;
						if (now - Val(a_actor, "since." + id, -10.0f) < 1.0f) {
							reps = static_cast<int>(Val(a_actor, "reps." + id, 0.0f));
						}
						g_prep.chances[i] = chanceOf(i, reps);
						outcome = 2.0f;
						if (roll() <= g_prep.chances[i]) {
							outcome = 1.0f;
						} else if (((TB("Threat", i) && TI("Demand", i) > 0) || TB("FightOnFail", i)) && roll() <= 90 - S[kNpcSpeech]) {
							outcome = 4.0f;  // words fail her, so she uses her fists
						}
					}
				}
			}
			SetRoll(nullptr, TI("RollId", i), outcome);
		}
		return g_prep.reasons;
	}

	std::vector<std::int32_t> PreparedChances(RE::StaticFunctionTag*) { return g_prep.chances; }

	// the subjects whose favor condition Papyrus works out first (a quest, something to bring, a place, an hour)
	std::vector<std::int32_t> FavorSubjects(RE::StaticFunctionTag*)
	{
		std::vector<std::int32_t> out;
		for (int i = 0; g_table.ok && i < g_table.count; ++i) {
			if (TI("NeedQuest", i) || TI("NeedItem", i) || TI("NeedCell", i) || TI("FromHour", i) > 0) {
				out.push_back(i);
			}
		}
		return out;
	}

	bool SubjectsReady(RE::StaticFunctionTag*, std::int32_t a_count) { return g_table.ok && g_table.count == a_count; }

	// the menu's subject lines (MenuText's loop): I|<i>|<category>|<label>|<1 can be asked>|<reason>|<1 advised>|<description>
	std::string PreparedItems(RE::StaticFunctionTag*, RE::Actor* a_actor, bool a_him)
	{
		std::string text;
		if (!a_actor || a_actor->GetFormID() != g_prep.actor) {
			return text;
		}
		for (int i = 0; i < static_cast<int>(g_prep.offered.size()); ++i) {
			if (!g_prep.offered[i]) {
				continue;
			}
			const auto global = RollGlobal(TI("RollId", i));
			const float outcome = global ? global->value : 0.0f;
			const bool available = outcome == 1.0f || outcome == 2.0f || outcome == 4.0f;
			const bool advised = available && g_prep.chances[i] >= 75 && !TB("Mean", i);
			std::string label = TS("Label", i), about = TS("Desc", i);
			if (a_him && TI("ForNpc", i) == 0 && TI("RivalOf", i) == 0) {
				label = ForHim(label);
				about = ForHim(about);
			}
			text += "I|" + std::to_string(i) + "|" + TS("Category", i) + "|" + label + "|" + (available ? "1" : "0") + "|" + g_prep.reasons[i] + "|" +
			        (advised ? "1" : "0") + "|" + about + "\n";
		}
		return text;
	}

	bool RegisterFunctions(RE::BSScript::IVirtualMachine* a_vm)
	{
		a_vm->RegisterFunction("SubjectsReady", "AML_Native", SubjectsReady, true);         // 0.14.77
		a_vm->RegisterFunction("PrepareSubjects", "AML_Native", PrepareSubjects);
		a_vm->RegisterFunction("PreparedChances", "AML_Native", PreparedChances, true);
		a_vm->RegisterFunction("FavorSubjects", "AML_Native", FavorSubjects, true);
		a_vm->RegisterFunction("PreparedItems", "AML_Native", PreparedItems);
		a_vm->RegisterFunction("PrimeFacts", "AML_Native", PrimeFacts);
		a_vm->RegisterFunction("NpcFacts", "AML_Native", NpcFacts);                        // 0.14.88 (main thread: one wait)                    // 0.14.80 (main thread: reads the actors)
		a_vm->RegisterFunction("CachedInFaction", "AML_Native", CachedInFaction, true);    // our copy only: at once
		a_vm->RegisterFunction("CachedBaseAV", "AML_Native", CachedBaseAV, true);
		a_vm->RegisterFunction("SetCustomStyle", "AML_Native", SetCustomStyle, true);     // 0.14.79
		a_vm->RegisterFunction("CustomStyles", "AML_Native", CustomStyles);
		a_vm->RegisterFunction("MenuStyleLine", "AML_Native", MenuStyleLine, true);         // 0.14.81
		a_vm->RegisterFunction("CloseCount", "AML_Native", CloseCount, true);             // 0.14.76
		a_vm->RegisterFunction("SincePress", "AML_Native", SincePress, true);             // 0.14.82
		a_vm->RegisterFunction("SetTopicTexts", "AML_Native", SetTopicTexts);             // 0.14.82 (main thread: forms)
		a_vm->RegisterFunction("CloseCountAtPress", "AML_Native", CloseCountAtPress, true);
		a_vm->RegisterFunction("WaitingShown", "AML_Native", WaitingShown);
		a_vm->RegisterFunction("WaitingFor", "AML_Native", WaitingFor);
		a_vm->RegisterFunction("HouseLocVersion", "AML_Native", HouseLocVersion);
		a_vm->RegisterFunction("CellOwnLocation", "AML_Native", CellOwnLocation);
		a_vm->RegisterFunction("SetCellLocation", "AML_Native", SetCellLocation);
		a_vm->RegisterFunction("CellPlugin", "AML_Native", CellPlugin);
		a_vm->RegisterFunction("CellPublic", "AML_Native", CellPublic);                    // 0.14.171
		a_vm->RegisterFunction("SetParentLocation", "AML_Native", SetParentLocation);
		a_vm->RegisterFunction("SetLocationName", "AML_Native", SetLocationName);
		a_vm->RegisterFunction("HouseRooms", "AML_Native", HouseRooms);
		a_vm->RegisterFunction("HoldOfHouse", "AML_Native", HoldOfHouse);
		// true : appelables sans attendre une image. Le script en fait des dizaines par conversation ; ces valeurs ont leur verrou.
		a_vm->RegisterFunction("IsLoaded", "AML_Native", IsLoaded, true);
		a_vm->RegisterFunction("GetValue", "AML_Native", GetValue, true);
		a_vm->RegisterFunction("SetValue", "AML_Native", SetValue, true);
		a_vm->RegisterFunction("ClearActor", "AML_Native", ClearActor, true);
		a_vm->RegisterFunction("AddReason", "AML_Native", AddReason, true);       // 0.14.90 (raisons : leur verrou, sans attente)
		a_vm->RegisterFunction("RemoveReason", "AML_Native", RemoveReason, true);
		a_vm->RegisterFunction("ReasonValue", "AML_Native", ReasonValue, true);
		a_vm->RegisterFunction("Opinion", "AML_Native", Opinion, true);
		a_vm->RegisterFunction("TopReasons", "AML_Native", TopReasons, true);
		a_vm->RegisterFunction("ReasonCount", "AML_Native", ReasonCount, true);
		a_vm->RegisterFunction("SpreadWord", "AML_Native", SpreadWord);  // 0.14.98 (reads the game's relationships: main thread)
		a_vm->RegisterFunction("SetRoll", "AML_Native", SetRoll, true);
		a_vm->RegisterFunction("GetRoll", "AML_Native", GetRoll, true);
		a_vm->RegisterFunction("UIReady", "AML_Native", UIReady);
		a_vm->RegisterFunction("OpenUI", "AML_Native", OpenUI);
		a_vm->RegisterFunction("CloseUI", "AML_Native", CloseUI);
		a_vm->RegisterFunction("AppendUI", "AML_Native", AppendUI);  // 0.14.86
		a_vm->RegisterFunction("BedsHere", "AML_Native", BedsHere);
		a_vm->RegisterFunction("SleepSpots", "AML_Native", SleepSpots);
		a_vm->RegisterFunction("AddLocationRef", "AML_Native", AddLocationRef);
		a_vm->RegisterFunction("ParentLocation", "AML_Native", ParentLocation);
		a_vm->RegisterFunction("SpotsHere", "AML_Native", SpotsHere);
		a_vm->RegisterFunction("DoorOther", "AML_Native", DoorOther);
		a_vm->RegisterFunction("DoorArrival", "AML_Native", DoorArrival);
		return true;
	}

	// ---------------------------------------------------------------- sauvegarde
	// DATA v1 : nb PNJ (u32), puis par PNJ : FormID (u32), nb valeurs (u32), puis par valeur : longueur (u16), cle, float.

	void OnSave(SKSE::SerializationInterface* a_intfc)
	{
		std::scoped_lock lock(g_lock);
		if (!a_intfc->OpenRecord(kRecord, kVersion)) {
			logger::error("sauvegarde : impossible d'ouvrir l'enregistrement");
			return;
		}
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(g_data.size()));
		for (const auto& [formId, values] : g_data) {
			a_intfc->WriteRecordData(formId);
			a_intfc->WriteRecordData(static_cast<std::uint32_t>(values.size()));
			for (const auto& [key, value] : values) {
				const auto len = static_cast<std::uint16_t>(key.size());
				a_intfc->WriteRecordData(len);
				a_intfc->WriteRecordData(key.data(), len);
				a_intfc->WriteRecordData(value);
			}
		}
		logger::info("sauvegarde : {} PNJ", g_data.size());
		// RSNS v1 : nb PNJ (u32), puis par PNJ : FormID (u32), nb raisons (u32), puis par raison : type u16, axe u8, fade u8, valeur i16, debut f32, fin f32
		if (!a_intfc->OpenRecord(kReasonRecord, kReasonVersion)) {
			logger::error("sauvegarde : impossible d'ouvrir l'enregistrement des raisons");
			return;
		}
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(g_reasons.size()));
		for (const auto& [formId, list] : g_reasons) {
			a_intfc->WriteRecordData(formId);
			a_intfc->WriteRecordData(static_cast<std::uint32_t>(list.size()));
			for (const auto& r : list) {
				a_intfc->WriteRecordData(r.type);
				a_intfc->WriteRecordData(r.axis);
				a_intfc->WriteRecordData(static_cast<std::uint8_t>(r.fade ? 1 : 0));
				a_intfc->WriteRecordData(r.value);
				a_intfc->WriteRecordData(r.start);
				a_intfc->WriteRecordData(r.end);
			}
		}
		logger::info("sauvegarde : raisons de {} PNJ", g_reasons.size());
		// HEAR v1 : comme RSNS, par base (TESNPC) : ce qui a ete entendu dire et pas encore vu
		if (!a_intfc->OpenRecord(kHeardRecord, kHeardVersion)) {
			logger::error("sauvegarde : impossible d'ouvrir l'enregistrement du bouche a oreille");
			return;
		}
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(g_heard.size()));
		for (const auto& [formId, list] : g_heard) {
			a_intfc->WriteRecordData(formId);
			a_intfc->WriteRecordData(static_cast<std::uint32_t>(list.size()));
			for (const auto& r : list) {
				a_intfc->WriteRecordData(r.type);
				a_intfc->WriteRecordData(r.axis);
				a_intfc->WriteRecordData(static_cast<std::uint8_t>(r.fade ? 1 : 0));
				a_intfc->WriteRecordData(r.value);
				a_intfc->WriteRecordData(r.start);
				a_intfc->WriteRecordData(r.end);
			}
		}
	}

	void LoadReasonsInto(SKSE::SerializationInterface* a_intfc, std::unordered_map<RE::FormID, std::vector<Reason>>& a_into, std::size_t a_max)
	{
		std::uint32_t actors = 0;
		a_intfc->ReadRecordData(actors);
		for (std::uint32_t i = 0; i < actors; ++i) {
			RE::FormID oldId = 0, newId = 0;
			std::uint32_t count = 0;
			a_intfc->ReadRecordData(oldId);
			a_intfc->ReadRecordData(count);
			const bool keep = a_intfc->ResolveFormID(oldId, newId);
			for (std::uint32_t j = 0; j < count; ++j) {
				Reason r;
				std::uint8_t fade = 0;
				a_intfc->ReadRecordData(r.type);
				a_intfc->ReadRecordData(r.axis);
				a_intfc->ReadRecordData(fade);
				a_intfc->ReadRecordData(r.value);
				a_intfc->ReadRecordData(r.start);
				a_intfc->ReadRecordData(r.end);
				r.fade = fade != 0;
				r.axis &= 3;
				if (keep && a_into[newId].size() < a_max) {
					a_into[newId].push_back(r);
				}
			}
		}
	}

	void LoadReasons(SKSE::SerializationInterface* a_intfc)
	{
		std::uint32_t actors = 0;
		a_intfc->ReadRecordData(actors);
		for (std::uint32_t i = 0; i < actors; ++i) {
			RE::FormID oldId = 0, newId = 0;
			std::uint32_t count = 0;
			a_intfc->ReadRecordData(oldId);
			a_intfc->ReadRecordData(count);
			const bool keep = a_intfc->ResolveFormID(oldId, newId);
			for (std::uint32_t j = 0; j < count; ++j) {
				Reason r;
				std::uint8_t fade = 0;
				a_intfc->ReadRecordData(r.type);
				a_intfc->ReadRecordData(r.axis);
				a_intfc->ReadRecordData(fade);
				a_intfc->ReadRecordData(r.value);
				a_intfc->ReadRecordData(r.start);
				a_intfc->ReadRecordData(r.end);
				r.fade = fade != 0;
				r.axis &= 3;
				if (keep && g_reasons[newId].size() < kMaxReasons) {
					g_reasons[newId].push_back(r);
				}
			}
		}
	}

	void OnLoad(SKSE::SerializationInterface* a_intfc)
	{
		std::scoped_lock lock(g_lock);
		g_data.clear();
		g_reasons.clear();
		g_heard.clear();
		std::uint32_t type, version, length;
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
			if (type == kReasonRecord && version == kReasonVersion) {
				LoadReasons(a_intfc);
				continue;
			}
			if (type == kHeardRecord && version == kHeardVersion) {  // 0.14.98
				LoadReasonsInto(a_intfc, g_heard, 8);
				continue;
			}
			if (type != kRecord || version != kVersion) {
				logger::warn("chargement : enregistrement inconnu ignore");
				continue;
			}
			std::uint32_t actors = 0;
			a_intfc->ReadRecordData(actors);
			for (std::uint32_t i = 0; i < actors; ++i) {
				RE::FormID oldId = 0, newId = 0;
				std::uint32_t count = 0;
				a_intfc->ReadRecordData(oldId);
				a_intfc->ReadRecordData(count);
				const bool keep = a_intfc->ResolveFormID(oldId, newId);  // faux si le plugin du PNJ a disparu
				for (std::uint32_t j = 0; j < count; ++j) {
					std::uint16_t len = 0;
					a_intfc->ReadRecordData(len);
					std::string key(len, '\0');
					a_intfc->ReadRecordData(key.data(), len);
					float value = 0.0f;
					a_intfc->ReadRecordData(value);
					if (keep) {
						Normalize(key);  // les sauvegardes d'avant 0.14.9 ont des cles comme "est.0.0.On"
						g_data[newId][std::move(key)] = value;
					}
				}
			}
		}
		logger::info("chargement : {} PNJ, raisons de {} PNJ", g_data.size(), g_reasons.size());
	}

	void OnRevert(SKSE::SerializationInterface*)
	{
		std::scoped_lock lock(g_lock);
		g_data.clear();
		g_reasons.clear();
		g_heard.clear();
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	logger::info("BondsOfSkyrim charge");
	SKSE::GetPapyrusInterface()->Register(RegisterFunctions);
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	SKSE::GetMessagingInterface()->RegisterListener(kNativePlugin, OnNativeMessage);  // 0.14.102 : le menu Scaleform
	const auto ser = SKSE::GetSerializationInterface();
	ser->SetUniqueID(kUniqueId);
	ser->SetSaveCallback(OnSave);
	ser->SetLoadCallback(OnLoad);
	ser->SetRevertCallback(OnRevert);
	return true;
}
