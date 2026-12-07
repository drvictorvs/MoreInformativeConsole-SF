#include "Highlight.h"

#include "AddressCheck.h"
#include "GameIDs.h"
#include "SafeMemory.h"
#include "Settings.h"

#include <mutex>
#include <system_error>

namespace MIC::Highlight
{
	namespace
	{
		using Ctor_t = void* (*)(void* a_storage, const GameID::HighlightStyle* a_style);
		using Clear_t = void (*)(void* a_manager);
		using SetStyle_t = void (*)(const std::uint32_t* a_styleHandle, const GameID::HighlightStyle* a_style);
		using VisitLeaves_t = bool (*)(void* a_visitor, void* a_root);
		using Get3D_t = void** (*)(RE::TESObjectREFR* a_ref, void** a_out);  // returns NiPointer<NiAVObject> through a_out
		using DeleteThis_t = void (*)(void* a_object);
		using GeometryTint_t = void (*)(void* a_manager, void* a_root, const float* a_rgba);

		constexpr std::size_t kGet3DSlot = 0xAC;  // TESObjectREFR vtable; confirmed in game by DropOverhaul-SF

		// What the game's visitor (GameID::HighlightAddVisitor_VTable) expects.
		struct Context
		{
			void*         manager;
			std::uint32_t styleHandle;
		};
		struct Visitor
		{
			const void* vtable;
			Context*    context;
		};

		std::mutex            g_lock;  // the console task can run on different threads
		alignas(16) std::byte g_storage[GameID::kHighlightManagerSize]{};  // never destroyed
		void*                 g_manager = nullptr;
		bool                  g_unavailable = false;
		std::uint32_t         g_styleVersion = 0;
		std::atomic<bool>     g_active{ false };  // something is highlighted
		RE::TESFormID         g_shownID = 0;
		const void*           g_shownRoot = nullptr;  // compared only, never dereferenced
		// Leaves under the highlighted root at the last walk. Highlighting records a change in the
		// renderer's tables for every geometry, so the same 3D is walked again only when this count
		// changes (equipment added or removed); counting is just a walk.
		std::uint32_t         g_shownLeaves = 0;

		// The game's own console tint (GameID::aConsoleSelectedRefColor).
		std::uint32_t*        g_gameTint = nullptr;
		bool                  g_gameTintLooked = false;
		std::atomic<bool>     g_gameTintWasOn{ false };  // found non-zero and turned off: clear leftover tints
		bool                  g_conflictsChecked = false;

		// A visitor of our own for the game's leaf walk: { vtable; ... }, slot 2 called per leaf with
		// (visitor, leaf); returning true stops the walk.
		struct LeafCounter
		{
			const void* const* vtable;
			std::uint32_t      count;
		};
		bool CountLeaf(LeafCounter* a_self, void*)
		{
			++a_self->count;
			return false;
		}
		void NoOp(LeafCounter*) {}
		const void* const kLeafCounterVTable[] = {
			reinterpret_cast<const void*>(&NoOp),
			reinterpret_cast<const void*>(&NoOp),
			reinterpret_cast<const void*>(&CountLeaf),
		};

		template <class T>
		T GameFunction(REL::ID a_id)
		{
			return reinterpret_cast<T>(REL::Relocation<std::uintptr_t>{ a_id }.address());
		}

		GameID::HighlightStyle MakeStyle()
		{
			const auto& settings = Settings::Get();
			const auto  rgb = settings.highlightColor & 0xFFFFFF;
			const auto  fillAlpha = static_cast<std::uint32_t>(std::lround(std::clamp(settings.highlightAlpha, 0.0, 1.0) * 255.0));

			// The outline's edge hardness follows the game's own [Highlight] setting.
			float hardness = 0.1f;
			if (Address::IsPresent(GameID::fDefaultHighlightOutlineHardness.id())) {
				float      game = 0.0f;
				const auto address = REL::Relocation<std::uintptr_t>{ GameID::fDefaultHighlightOutlineHardness }.address();
				if (Safe::Read(reinterpret_cast<const void*>(address), game) && std::isfinite(game) && game > 0.0f && game <= 10.0f) {
					hardness = game;
				}
			}

			GameID::HighlightStyle style{};
			style.fill = (fillAlpha << 24) | rgb;
			style.outline = 0xFF000000u | rgb;
			style.thickness = static_cast<float>(std::clamp(settings.highlightOutline, 0.0, 20.0));
			style.hardness = hardness;
			return style;
		}

		std::uint32_t StyleHandle()
		{
			std::uint32_t handle = 0;
			std::memcpy(&handle, g_storage + GameID::kHighlightManager_Style, sizeof(handle));
			return handle;
		}

		void* Manager()
		{
			if (g_manager || g_unavailable) {
				return g_manager;
			}
			if (!Address::Get().selectionHighlight) {
				g_unavailable = true;
				return nullptr;
			}
			const auto style = MakeStyle();
			GameFunction<Ctor_t>(GameID::HighlightManager_Ctor)(g_storage, &style);
			g_manager = g_storage;
			g_styleVersion = Settings::Get().version;
			REX::INFO("Selection highlight: created a highlight manager (style handle {:06X}, fill {:08X}, outline {:08X}, thickness {})",
				StyleHandle() & 0xFFFFFF, style.fill, style.outline, style.thickness);
			return g_manager;
		}

		void ClearLocked()
		{
			if (g_manager && g_active.load()) {
				GameFunction<Clear_t>(GameID::HighlightManager_Clear)(g_manager);
			}
			g_active.store(false);
			g_shownID = 0;
			g_shownRoot = nullptr;
			g_shownLeaves = 0;
		}

		std::uint32_t CountLeaves(void* a_root)
		{
			LeafCounter counter{ kLeafCounterVTable, 0 };
			GameFunction<VisitLeaves_t>(GameID::NiAVObject_VisitLeaves)(&counter, a_root);
			return counter.count;
		}

		// Clears the game's own tint from a reference it was left on (the game only clears it while
		// its color is non-zero).
		void ClearGameTint(void* a_root)
		{
			if (!Address::Get().gameTint) {
				return;
			}
			auto* manager = *reinterpret_cast<void**>(REL::Relocation<std::uintptr_t>{ GameID::GeometryTint_Manager }.address());
			if (!manager) {
				return;
			}
			const float none[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			GameFunction<GeometryTint_t>(GameID::GeometryTint_Set)(manager, a_root, none);
		}

		std::uint32_t* GameTint()
		{
			if (g_gameTintLooked) {
				return g_gameTint;
			}
			g_gameTintLooked = true;
			if (!Address::Get().gameTint) {
				return nullptr;
			}
			// Make sure the ID still names this setting before writing to it.
			constexpr std::string_view kName = "aConsoleSelectedRefColor:Menu";
			const auto  keyAddress = REL::Relocation<std::uintptr_t>{ GameID::aConsoleSelectedRefColor_Key }.address();
			const char* name = nullptr;
			if (!Safe::Read(reinterpret_cast<const void*>(keyAddress), name) || !name || Safe::CString(name, 64) != kName) {
				REX::WARN("Selection highlight: the game's {} setting isn't where expected; its tint is left alone", kName);
				return nullptr;
			}
			auto* value = reinterpret_cast<std::uint32_t*>(REL::Relocation<std::uintptr_t>{ GameID::aConsoleSelectedRefColor }.address());
			if (!Safe::Readable(value, sizeof(std::uint32_t))) {
				return nullptr;
			}
			g_gameTint = value;
			return g_gameTint;
		}

		// Console Command Runner runs the .toml files in its folder; any that set the console tint.
		std::vector<std::string> TintSetters()
		{
			std::vector<std::string> found;
			const std::filesystem::path folder("Data/SFSE/Plugins/ConsoleCommandRunner");
			std::error_code             ec;
			if (!std::filesystem::is_directory(folder, ec)) {
				return found;
			}
			for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
				if (!it->is_regular_file(ec) || it->path().extension() != ".toml" || it->file_size(ec) > (1u << 20)) {
					continue;
				}
				std::ifstream file(it->path(), std::ios::binary);
				std::string   text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
				std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (text.find("aconsoleselectedrefcolor") != std::string::npos) {
					found.push_back(std::filesystem::relative(it->path(), folder, ec).string());
				}
			}
			return found;
		}

		void ReportTintSetters()
		{
			const auto files = TintSetters();
			if (files.empty()) {
				return;
			}
			std::string list;
			for (const auto& file : files) {
				list += (list.empty() ? "" : ", ") + file;
			}
			REX::WARN("Selection highlight: Console Command Runner file(s) set aConsoleSelectedRefColor:Menu: {}. "
					  "The mod turns that tint off while its own highlight is on.", list);
			const auto impact = std::format(
				"{} (Console Command Runner) sets the game's console tint, aConsoleSelectedRefColor:Menu. More Informative "
				"Console turns that tint off while its own selection highlight is on, so the other mod has no effect; a "
				"reference selected in the moment between the two can keep the other tint until it unloads.",
				list);
			const auto nextSteps = std::format(
				"Remove {} from Data\\SFSE\\Plugins\\ConsoleCommandRunner (or uninstall the mod that added it), or turn off "
				"\"Highlight the selected reference\" in More Informative Console's settings to keep the other mod's tint.",
				files.size() == 1 ? files.front() : "those files");
			OSF::ReportIssue("console-tint-conflict", true, "Another mod sets the console selection tint", impact.c_str(), nextSteps.c_str());
		}


		// The reference's 3D with a reference held, or nullptr when it isn't loaded.
		void* Get3D(RE::TESObjectREFR* a_ref)
		{
			auto** vtable = *reinterpret_cast<void***>(a_ref);
			void*  root = nullptr;
			reinterpret_cast<Get3D_t>(vtable[kGet3DSlot])(a_ref, &root);
			return root;
		}

		// Drops the reference Get3D took, as NiPointer would (NiRefObject: refcount +8, DeleteThis slot 1).
		void Release(void* a_object)
		{
			auto& count = *reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(a_object) + 8);
			if (std::atomic_ref<std::uint32_t>(count).fetch_sub(1) == 1) {
				reinterpret_cast<DeleteThis_t>((*reinterpret_cast<void***>(a_object))[1])(a_object);
			}
		}
	}

	void Show(RE::TESObjectREFR* a_ref)
	{
		std::lock_guard guard(g_lock);
		const auto&     settings = Settings::Get();
		if (!settings.highlightSelection || !a_ref) {
			ClearLocked();
			return;
		}
		auto* manager = Manager();
		if (!manager) {
			return;
		}
		if (g_styleVersion != settings.version) {
			const auto style = MakeStyle();
			const auto handle = StyleHandle();
			GameFunction<SetStyle_t>(GameID::HighlightStyle_Set)(&handle, &style);
			g_styleVersion = settings.version;
		}

		void* root = Get3D(a_ref);
		if (!root) {
			ClearLocked();
			return;
		}
		// Another reference, or new 3D for the same one: start over. The same 3D is walked again only
		// when it gained or lost geometry (equipment); walking what's already highlighted is harmless.
		const auto leaves = CountLeaves(root);
		const bool newSelection = a_ref->GetFormID() != g_shownID || root != g_shownRoot;
		if (newSelection) {
			ClearLocked();
			if (g_gameTintWasOn.load()) {
				ClearGameTint(root);  // tinted by the game before its tint was turned off
			}
		} else if (g_active.load() && leaves == g_shownLeaves) {
			Release(root);
			return;
		}
		g_shownLeaves = leaves;
		Context context{ manager, StyleHandle() };
		Visitor visitor{ reinterpret_cast<const void*>(REL::Relocation<std::uintptr_t>{ GameID::HighlightAddVisitor_VTable }.address()), &context };
		GameFunction<VisitLeaves_t>(GameID::NiAVObject_VisitLeaves)(&visitor, root);
		g_active.store(true);
		g_shownID = a_ref->GetFormID();
		g_shownRoot = root;
		Release(root);
	}

	void Hide()
	{
		if (!g_active.load()) {
			return;
		}
		std::lock_guard guard(g_lock);
		ClearLocked();
	}

	void KeepGameTintOff()
	{
		if (!Settings::Get().highlightSelection) {
			return;  // the game's tint is the user's to use then
		}
		auto* tint = GameTint();
		if (!tint) {
			return;
		}
		if (!g_conflictsChecked) {
			g_conflictsChecked = true;
			ReportTintSetters();
		}
		if (const auto value = *tint; value != 0) {
			*tint = 0;
			if (!g_gameTintWasOn.exchange(true)) {
				REX::INFO("Selection highlight: the game's console tint (aConsoleSelectedRefColor:Menu) was {:08X}; set to 0 "
						  "while the mod's highlight is on", value);
			}
			// The reference selected now may carry that tint: re-show it, which clears it.
			std::lock_guard guard(g_lock);
			g_shownID = 0;
		}
	}
}
