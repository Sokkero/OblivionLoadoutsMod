// SPDX-License-Identifier: GPL-3.0-or-later
// Resolving an inventory row's InventoryIndex to the item (game functions and their IDs) follows Menus Revamped by
// cfa911 (see NOTICE.md).

#include "ui/LoadoutMarks.h"

#include "Loadouts.h"
#include "Reflect.h"
#include "TesThread.h"
#include "ui/UiCall.h"
#include "ui/UiWidgets.h"

#include <map>
#include <optional>

namespace loadoutmarks
{
	namespace
	{
		constexpr float     kDot = 8.0f;   // diameter, canvas units
		constexpr double    kGap = 4.0;    // between the dot and the item icon
		constexpr double    kEdge = 2.0;   // between the row's left edge and the dot
		constexpr float     kFill[4] = { 0.30f, 0.19f, 0.08f, 0.92f };   // the active loadout button's brown
		constexpr float     kOutline[4] = { 0.12f, 0.07f, 0.03f, 1.0f };
		constexpr ULONGLONG kRefreshMs = 250;   // the loadout set is rebuilt this often while open (manual equips)
		constexpr ULONGLONG kMeasureMs = 500;   // the dot's place is checked this often once known
		constexpr int       kMaxIndex = 1000000;

		// UMG enum values
		constexpr std::uint8_t kCollapsed = 1;
		constexpr std::uint8_t kHidden = 2;
		constexpr std::uint8_t kHitTestInvisible = 3;   // drawn, never takes a click
		constexpr std::uint8_t kAlignCenter = 2;

		// ---------------------------------------------------------------------------------------------------------
		// TES thread: an InventoryIndex to the form it shows. The game resolves the index into a copy of the
		// player's ItemChange (freed again here), the same call the inventory menu makes (1.512.105).
		// ---------------------------------------------------------------------------------------------------------

		// A list item with the InventoryIndex it had when asked. Keyed by the item object too: a rebuild (after every
		// equip and switch) makes new items whose indices can mean other items, and a new item may still hold a
		// placeholder index for a frame.
		struct Key
		{
			UE::UObject* item;
			std::int32_t object;   // the item's object-array slot
			std::int32_t index;

			auto operator<=>(const Key&) const = default;
		};

		std::mutex                         g_formsLock;
		std::map<Key, std::uint32_t>       g_forms;   // -> form ID (0 = nothing there)
		std::atomic<bool>                  g_pending{ false };

		std::uint32_t ResolveIndex(RE::PlayerCharacter* a_player, std::int32_t a_index)
		{
			static REL::Relocation<RE::ItemChange* (*)(RE::TESObjectREFR*, int, bool)> resolve{ REL::ID(405455) };
			static REL::Relocation<void (*)(RE::ItemChange*)>                         destroy{ REL::ID(407566) };
			static REL::Relocation<void (*)(void*, std::size_t)>                      deallocate{ REL::ID(106342) };
			RE::ItemChange* copy = resolve(a_player, a_index, false);
			if (!copy) {
				return 0;
			}
			const std::uint32_t formID = copy->object ? copy->object->GetFormID() : 0;
			destroy(copy);
			deallocate(copy, sizeof(RE::ItemChange));
			return formID;
		}

		// Resolves only keys not known yet; a known key is never asked again. A switch rebuilds the game's item list on
		// this thread before the list view gets its new items: the old items' indices, asked again then, would name
		// other items for a frame (every row flashed a dot). a_shown: the keys to keep, the rest is dropped.
		void Resolve(std::vector<Key> a_new, std::vector<Key> a_shown)
		{
			auto*                        player = RE::PlayerCharacter::GetSingleton();
			std::map<Key, std::uint32_t> resolved;
			for (const auto& key : a_new) {
				resolved[key] = player ? ResolveIndex(player, key.index) : 0;
			}
			{
				std::scoped_lock l(g_formsLock);
				std::map<Key, std::uint32_t> forms;
				for (const auto& key : a_shown) {
					if (const auto it = g_forms.find(key); it != g_forms.end()) {
						forms.insert(*it);
					} else if (const auto r = resolved.find(key); r != resolved.end()) {
						forms.insert(*r);
					}
				}
				g_forms = std::move(forms);
			}
			g_pending = false;
		}

		// game thread: the form of a list item, nullopt while not resolved
		std::optional<std::uint32_t> FormAt(const Key& a_key)
		{
			std::scoped_lock l(g_formsLock);
			const auto       it = g_forms.find(a_key);
			return it != g_forms.end() ? std::optional(it->second) : std::nullopt;
		}

		// ---------------------------------------------------------------------------------------------------------
		// game thread: rows and their dots
		// ---------------------------------------------------------------------------------------------------------

		struct Row
		{
			reflect::Handle entry, mark, anchor;   // anchor: the item icon (or the name), the dot sits left of it
			Key             key{ nullptr, -1, -1 };   // the item shown now and its InventoryIndex (index -1: none)
			bool            marked = false;            // the dot is shown
		};

		reflect::Handle  g_owner, g_list;   // owner: the inventory, or the barter / container menu's player side
		Menu             g_menu = Menu::kInventory;
		std::vector<Row> g_rows;            // the rows of g_list made so far
		double           g_shifts[2]{};     // per menu: the dots' render translation (x), canvas units (the rows differ in width)
		bool             g_shiftsKnown[2]{};

		double& ShiftX() { return g_shifts[static_cast<int>(g_menu)]; }
		bool&   ShiftKnown() { return g_shiftsKnown[static_cast<int>(g_menu)]; }
		ULONGLONG        g_nextRefresh = 0, g_nextMeasure = 0, g_censusAt = 0;
		std::uint32_t    g_logged = 0;    // problems already logged, one bit each

		enum Problem : std::uint32_t
		{
			kNoList = 1 << 0,
			kNoEntries = 1 << 1,
			kNoRowLayout = 1 << 2,
			kNoItem = 1 << 3,
			kNoIndex = 1 << 4,
			kNoIcon = 1 << 5,
			kNoRoom = 1 << 6,
			kNoRefreshCheck = 1 << 7,
		};

		void Report(Problem a_problem, const std::string& a_what)
		{
			if (!(g_logged & a_problem)) {
				g_logged |= a_problem;
				logger::warn("marks: {}", a_what);
			}
		}

		UE::UObject* Live(const reflect::Handle& a_h)
		{
			auto* o = reflect::Get(a_h);
			return o && reflect::Usable(o) ? o : nullptr;
		}

		// the list view holding the rows (the inventory's list widget, or the list view inside it)
		UE::UObject* FindList(UE::UObject* a_inventory)
		{
			auto* list = ui::FindInTree(a_inventory, "inv_cont_listview");
			if (!list) {
				return nullptr;
			}
			if (ui::Call has(list, L"GetDisplayedEntryWidgets"); has) {
				return list;
			}
			for (const wchar_t* getter : { L"GetListView", L"GetItemListView" }) {
				ui::Call get(list, getter);
				if (get && get.Size("ReturnValue") == sizeof(void*) && get.RunGuarded()) {
					auto* inner = get.Get<UE::UObject*>("ReturnValue");
					if (ui::Call has(inner, L"GetDisplayedEntryWidgets"); inner && has) {
						return inner;
					}
				}
			}
			return nullptr;
		}

		// the row widgets the list shows now (GetDisplayedEntryWidgets returns a copy: its memory is ours to free)
		std::vector<UE::UObject*> Displayed(UE::UObject* a_list)
		{
			struct RawArray
			{
				UE::UObject** data;
				std::int32_t  num, max;
			};
			std::vector<UE::UObject*> out;
			ui::Call                  get(a_list, L"GetDisplayedEntryWidgets");
			if (!get || get.Size("ReturnValue") != sizeof(RawArray) || !get.RunGuarded()) {
				Report(kNoEntries, "the inventory list does not give its rows - items in a loadout are not marked");
				return out;
			}
			const auto arr = get.Get<RawArray>("ReturnValue");
			if (arr.data && arr.num > 0) {
				out.assign(arr.data, arr.data + std::min(arr.num, 256));
			}
			if (arr.data) {
				UE::FMemory::Free(arr.data);
			}
			return out;
		}

		// where a_object implements a_interface (what the engine passes as a TScriptInterface's interface pointer)
		void* InterfaceAddress(UE::UObject* a_object, UE::UClass* a_interface)
		{
			struct Implemented
			{
				UE::UClass*  cls;
				std::int32_t pointerOffset;
				bool         implementedByK2;
			};
			struct RawArray
			{
				Implemented* data;
				std::int32_t num, max;
			};
			for (UE::UClass* c = a_object->GetClass(); c && a_interface; c = c->GetSuperClass()) {
				const auto* arr = reinterpret_cast<const RawArray*>(&c->interfaces);
				for (std::int32_t i = 0; arr->data && i < arr->num && i < 64; ++i) {
					const auto& it = arr->data[i];
					if (it.cls && it.cls->IsChildOf(a_interface)) {
						return it.implementedByK2 ? nullptr : reinterpret_cast<std::uint8_t*>(a_object) + it.pointerOffset;
					}
				}
			}
			return nullptr;
		}

		// the list item a row shows now
		UE::UObject* ItemOf(UE::UObject* a_entry)
		{
			static UE::UClass*  iface = nullptr;
			static UE::UObject* library = nullptr;
			if (!library) {
				iface = ui::Class(L"/Script/UMG.UserObjectListEntry");
				auto* cls = ui::Class(L"/Script/UMG.UserObjectListEntryLibrary");
				library = cls ? cls->GetDefaultObject(false) : nullptr;
			}
			struct ScriptInterface
			{
				UE::UObject* object;
				void*        iface;
			};
			ui::Call get(library, L"GetListItemObject");
			if (!get || get.Size("UserObjectListEntry") != sizeof(ScriptInterface) || get.Size("ReturnValue") != sizeof(void*)) {
				Report(kNoItem, "UserObjectListEntryLibrary.GetListItemObject not found - items in a loadout are not marked");
				return nullptr;
			}
			get.Set("UserObjectListEntry", ScriptInterface{ a_entry, InterfaceAddress(a_entry, iface) });
			auto* item = get.RunGuarded() ? get.Get<UE::UObject*>("ReturnValue") : nullptr;
			return item && reflect::Usable(item) ? item : nullptr;
		}

		// an inventory list item's InventoryIndex, -1 when unknown
		std::int32_t IndexOf(UE::UObject* a_item)
		{
			ui::Call get(a_item, L"GetInventoryIndex");
			if (!get || get.Size("ReturnValue") != sizeof(std::int32_t)) {
				Report(kNoIndex, std::format("inventory item {} has no GetInventoryIndex - items in a loadout are not marked", ui::Name(a_item->GetClass())));
				return -1;
			}
			const std::int32_t index = get.RunGuarded() ? get.Get<std::int32_t>("ReturnValue") : -1;
			return index >= 0 && index < kMaxIndex ? index : -1;
		}

		void SetVisibility(UE::UObject* a_widget, std::uint8_t a_visibility)
		{
			ui::CallFirst(a_widget, L"SetVisibility", a_visibility);
		}

		std::optional<std::uint8_t> GetVisibility(UE::UObject* a_widget)
		{
			ui::Call get(a_widget, L"GetVisibility");
			if (!get || get.Size("ReturnValue") != 1 || !get.Run()) {
				return std::nullopt;
			}
			return get.Get<std::uint8_t>("ReturnValue");
		}

		// The list has new items but has not yet given them to its rows. It does that while Slate paints (after every
		// callback of ours) and paints the rows in the same pass: a dot set before would sit on the row its item had
		// before (a switch reorders the rows, every dot jumped for a frame). So all dots are hidden until the rows
		// have their items.
		bool RefreshPending(UE::UObject* a_list)
		{
			ui::Call get(a_list, L"IsRefreshPending");
			if (!get || get.Size("ReturnValue") != 1) {
				Report(kNoRefreshCheck, "the inventory list has no IsRefreshPending: dots may jump for a frame when the list is rebuilt");
				return false;
			}
			return get.Run() && get.Get<bool>("ReturnValue");
		}

		// every dot made, not only the shown rows': while refreshing, the list may already have released its rows
		int HideAll()
		{
			int hidden = 0;
			for (auto& row : g_rows) {
				if (row.marked) {
					if (auto* mark = Live(row.mark)) {
						SetVisibility(mark, kCollapsed);
						++hidden;
					}
					row.marked = false;
				}
			}
			return hidden;
		}

		// ---------------------------------------------------------------------------------------------------------
		// A row is given its item (OnListItemObjectSet) while Slate paints, after every per-frame callback, and drawn
		// in the same pass: only a dot set right then is never on the wrong row for a frame (a switch reorders the
		// rows). So the rows' ProcessEvent is watched, through a vtable ENTRY swap of the row's native class, slot
		// 0x4D: no code is patched, and it chains with Menus Revamped's identical swap in either order (each side
		// keeps the pointer it found and calls it). Blueprint row classes share their native parent's vtable: one
		// swap per vtable, the original kept per vtable; each row class adds its own OnListItemObjectSet.
		// ---------------------------------------------------------------------------------------------------------

		constexpr std::size_t kProcessEventSlot = 0x4D;
		constexpr int         kMaxWatched = 8;
		using ProcessEvent_t = void (*)(UE::UObject*, UE::UFunction*, void*);

		struct Swapped
		{
			void**         vtable;
			ProcessEvent_t original;   // what was in its slot
		};
		struct Watched
		{
			UE::UFunction* itemSet;   // a row class's OnListItemObjectSet
			std::int32_t   param;     // its ListItemObject parameter
		};

		// fixed arrays, published by their counts: ProcessEvent may run on other threads while one is added
		Swapped                  g_swapped[kMaxWatched]{};
		std::atomic<int>         g_swappedCount{ 0 };
		Watched                  g_watched[kMaxWatched]{};
		std::atomic<int>         g_watchedCount{ 0 };
		std::vector<UE::UClass*> g_tried;               // row classes looked at (game thread)
		bool                     g_watchFailed = false;  // some row class could not be watched

		// the rows' items are followed as they are set: no need to hide the dots while the list refreshes
		bool Watching() { return !g_watchFailed && g_swappedCount.load(std::memory_order_acquire) > 0; }

		void OnItemSet(UE::UObject* a_entry, void* a_params, std::int32_t a_param)
		{
			if (!Live(g_owner) || !a_params) {
				return;
			}
			const auto row = std::ranges::find_if(g_rows, [a_entry](const Row& r) { return r.entry.ptr == a_entry; });
			auto*      mark = row != g_rows.end() ? Live(row->mark) : nullptr;
			if (!mark) {
				return;   // not a row of the list shown now (the merchant's side, a closed menu)
			}
			UE::UObject* item = nullptr;
			std::memcpy(&item, static_cast<std::uint8_t*>(a_params) + a_param, sizeof(item));
			item = item && reflect::Usable(item) ? item : nullptr;
			row->key = { item, item ? item->internalIndex : -1, item ? IndexOf(item) : -1 };
			const auto form = row->key.index >= 0 ? FormAt(row->key) : std::nullopt;
			const bool want = form.value_or(0) != 0 && loadouts::InAnyLoadout(*form);   // unknown yet: hidden until resolved
			if (want != row->marked) {
				SetVisibility(mark, want ? kHitTestInvisible : kCollapsed);
				row->marked = want;
			}
		}

		void RowProcessEvent(UE::UObject* a_obj, UE::UFunction* a_fn, void* a_params)
		{
			// only reached through a swapped slot: the object's vtable is one of them
			void* const* vt = *reinterpret_cast<void* const* const*>(a_obj);
			const int    swapped = g_swappedCount.load(std::memory_order_acquire);
			auto         original = g_swapped[0].original;
			for (int i = 0; i < swapped; ++i) {
				if (g_swapped[i].vtable == vt) {
					original = g_swapped[i].original;
					break;
				}
			}
			original(a_obj, a_fn, a_params);   // the body first: the row shows its new item, then its dot follows
			if (!a_fn) {
				return;
			}
			const int watched = g_watchedCount.load(std::memory_order_acquire);
			for (int i = 0; i < watched; ++i) {
				if (g_watched[i].itemSet == a_fn) {
					OnItemSet(a_obj, a_params, g_watched[i].param);
					return;
				}
			}
		}

		// once per row class: when it cannot be watched, the dots are hidden for a frame while the list refreshes
		void WatchRows(UE::UObject* a_entry)
		{
			auto* cls = a_entry->GetClass();
			if (!cls || std::ranges::find(g_tried, cls) != g_tried.end()) {
				return;
			}
			g_tried.push_back(cls);
			auto fail = [&](const std::string& a_why) {
				g_watchFailed = true;
				logger::warn("marks: {} rows cannot be watched ({}) - dots are hidden for a frame when the list is rebuilt", ui::Name(cls), a_why);
			};
			auto*      fn = a_entry->FindFunction(UE::FName(L"OnListItemObjectSet", UE::EFindName::Find));
			const auto param = fn ? reflect::Offset(reinterpret_cast<UE::UStruct*>(fn), "ListItemObject") : -1;
			auto*      cdo = cls->GetDefaultObject(false);
			void**     vt = cdo ? *reinterpret_cast<void***>(cdo) : nullptr;
			if (!fn || param < 0 || reflect::Size(reinterpret_cast<UE::UStruct*>(fn), "ListItemObject") != sizeof(void*)) {
				return fail(fn ? "OnListItemObjectSet has no ListItemObject" : "no OnListItemObjectSet");
			}
			if (!vt || !vt[kProcessEventSlot]) {
				return fail("no vtable");
			}
			const int watched = g_watchedCount.load();
			const int swapped = g_swappedCount.load();
			if (watched >= kMaxWatched) {
				return fail("too many row classes");
			}
			const bool known = std::any_of(g_swapped, g_swapped + swapped, [vt](const Swapped& s) { return s.vtable == vt; });
			if (!known) {
				if (swapped >= kMaxWatched) {
					return fail("too many vtables");
				}
				void** slot = &vt[kProcessEventSlot];
				DWORD  old = 0;
				if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
					return fail(std::format("VirtualProtect {}", GetLastError()));
				}
				g_swapped[swapped] = { vt, reinterpret_cast<ProcessEvent_t>(*slot) };   // known before the slot points at us
				g_swappedCount.store(swapped + 1, std::memory_order_release);
				*slot = reinterpret_cast<void*>(&RowProcessEvent);
				DWORD ignored = 0;
				VirtualProtect(slot, sizeof(void*), old, &ignored);
				logger::info("marks: watching rows through vtable {:p} (previous ProcessEvent {:p})", static_cast<void*>(vt), reinterpret_cast<void*>(g_swapped[swapped].original));
			}
			g_watched[watched] = { fn, param };
			g_watchedCount.store(watched + 1, std::memory_order_release);
			logger::info("marks: watching {} rows", ui::Name(cls));
		}

		void Shift(UE::UObject* a_mark)
		{
			ui::CallFirst(a_mark, L"SetRenderTranslation", std::array{ ShiftX(), 0.0 });
		}

		// the item icon (a WBP_OriginalMenu_InventoryIconEntry) among a panel's children, a few levels down
		UE::UObject* FindIcon(UE::UObject* a_panel, int a_depth = 0)
		{
			for (auto* slot : ui::Slots(a_panel)) {
				auto* child = ui::Content(slot);
				if (!child || !child->GetClass()) {
					continue;
				}
				if (ui::Name(child->GetClass()).starts_with("WBP_OriginalMenu_InventoryIconEntry")) {
					return child;
				}
				if (a_depth < 3) {
					if (auto* found = FindIcon(child, a_depth + 1)) {
						return found;
					}
				}
			}
			return nullptr;
		}

		// The icon starts at the row's left edge, where a dot in front of it would be clipped: its slot gets a wider
		// left padding, so the icon and the name move right by the dot and the gap (the name column shrinks, the value
		// columns stay where they are).
		void MakeRoomBefore(UE::UObject* a_icon)
		{
			auto*      slot = ui::Prop(a_icon, "Slot");
			const auto off = slot ? reflect::Offset(slot->GetClass(), "Padding") : -1;
			if (off < 0 || reflect::Size(slot->GetClass(), "Padding") != 16) {
				Report(kNoRoom, std::format("the item icon's slot ({}) has no padding: the dot may be cut off", slot ? ui::Name(slot->GetClass()) : "none"));
				return;
			}
			std::array<float, 4> padding{};
			std::memcpy(padding.data(), reflect::At<std::uint8_t>(slot, off), sizeof(padding));
			padding[0] += static_cast<float>(kDot + kGap + kEdge);
			ui::CallFirst(slot, L"SetPadding", padding);
		}

		// the row's dot: found again (rows outlive a menu close) or made now, collapsed
		Row MakeRow(UE::UObject* a_entry)
		{
			Row   row{ reflect::Hold(a_entry) };
			auto* box = ui::FindInTree(a_entry, "inv_entry_horizontal");
			auto* name = ui::FindInTree(a_entry, "inv_entry_name");
			if (!box || !name) {
				Report(kNoRowLayout, std::format("row {} has no inv_entry_horizontal / inv_entry_name - items in a loadout are not marked", ui::Name(a_entry->GetClass())));
				return row;
			}
			auto* icon = FindIcon(box);
			if (!icon) {
				Report(kNoIcon, std::format("row {} has no item icon: the dot goes left of the name instead", ui::Name(a_entry->GetClass())));
			}
			row.anchor = reflect::Hold(icon ? icon : name);
			if (auto* mark = ui::FindInTree(a_entry, "GearLoadouts_Mark")) {
				row.mark = reflect::Hold(mark);
				SetVisibility(mark, kCollapsed);
				Shift(mark);
				return row;
			}
			auto* mark = ui::NewWidget(box->GetOuter(), L"/Script/UMG.Border", L"GearLoadouts_Mark");   // outer: the row's widget tree
			if (!mark) {
				return row;
			}
			if (icon) {
				MakeRoomBefore(icon);   // once per row: a found mark above means the room was made with it
			}
			SetVisibility(mark, kCollapsed);
			const float half = kDot / 2.0f;
			const float padding[4] = { half, half, half, half };   // no content: the padding is the size
			ui::CallFirst(mark, L"SetPadding", padding);
			ui::RoundedBorder(mark, kFill, kOutline, 1.0f, half);
			Shift(mark);

			ui::Call add(box, L"AddChildToHorizontalBox");
			add.Set("Content", mark);
			add.Run();
			if (auto* slot = add.Get<UE::UObject*>("ReturnValue")) {
				struct SlateChildSize
				{
					float        value;
					std::uint8_t rule;   // 0 Automatic
					std::uint8_t pad[3];
				} size{ 1.0f, 0, {} };
				ui::CallFirst(slot, L"SetSize", size);
				const float slotPadding[4] = { -kDot, 0.0f, 0.0f, 0.0f };   // takes no room: nothing in the row moves
				ui::CallFirst(slot, L"SetPadding", slotPadding);
				ui::CallFirst(slot, L"SetVerticalAlignment", kAlignCenter);
			}
			row.mark = reflect::Hold(mark);
			return row;
		}

		// moves every dot just left of its row's item icon, measured on one shown dot (all rows of a list share one layout)
		void MeasureShift(const std::vector<Row*>& a_shown)
		{
			for (const Row* row : a_shown) {
				auto* mark = row->marked ? Live(row->mark) : nullptr;
				auto* anchor = mark ? Live(row->anchor) : nullptr;
				double mx = 0, my = 0, mw = 0, mh = 0, nx = 0, ny = 0, nw = 0, nh = 0;
				if (!anchor || !ui::Measure(mark, mx, my, mw, mh) || !ui::Measure(anchor, nx, ny, nw, nh) || mw <= 0) {
					continue;
				}
				const double scale = mw / kDot;   // viewport units per canvas unit
				const double shift = ShiftX() + (nx - kGap * scale - mw - mx) / scale;
				if (!ShiftKnown() || std::abs(shift - ShiftX()) > 0.5) {
					if (!ShiftKnown()) {
						logger::info("marks: dot placed {:.1f} units from the row's end ({})", shift, g_menu == Menu::kTrade ? "barter / container" : "inventory");
					}
					ShiftX() = shift;
					for (const auto& r : g_rows) {
						if (auto* m = Live(r.mark)) {
							Shift(m);
						}
					}
				}
				ShiftKnown() = true;
				return;
			}
		}

		void LogCensus(const std::vector<Row*>& a_shown)
		{
			int         withMark = 0, withIndex = 0, resolved = 0, withForm = 0, marked = 0;
			std::string sample;
			for (const Row* row : a_shown) {
				const auto form = row->key.index >= 0 ? FormAt(row->key) : std::nullopt;
				withMark += Live(row->mark) != nullptr;
				withIndex += row->key.index >= 0;
				resolved += form.has_value();
				withForm += form.value_or(0) != 0;
				marked += row->marked;
				if (sample.empty()) {
					sample = std::format("first row: index {} -> form 0x{:08X} (in a loadout: {})", row->key.index, form.value_or(0),
						form.value_or(0) && loadouts::InAnyLoadout(*form));
				}
			}
			logger::info("marks: {} rows shown: {} with a dot widget, {} with an index, {} resolved, {} with a form, {} marked; {} forms in loadouts; {}",
				a_shown.size(), withMark, withIndex, resolved, withForm, marked, loadouts::MarksCount(), sample.empty() ? std::string("no rows") : sample);
		}
	}

	void OnMenu(UE::UObject* a_owner, Menu a_menu)
	{
		if (reflect::Get(g_owner) != a_owner) {
			g_rows.clear();   // another list's rows: found again (with their dots) if that list comes back
		}
		g_owner = reflect::Hold(a_owner);
		g_menu = a_menu;
		g_list = {};
		g_nextRefresh = 0;
		g_nextMeasure = 0;
		g_censusAt = a_owner ? GetTickCount64() + 1000 : 0;
	}

	void LateTick()
	{
		auto* list = Live(g_owner) && !Watching() ? Live(g_list) : nullptr;   // watching the rows: nothing to hide
		if (list && RefreshPending(list)) {
			HideAll();
		}
	}

	void Tick()
	{
		auto* owner = Live(g_owner);
		if (!owner) {
			return;
		}
		auto* list = Live(g_list);
		if (!list) {
			list = FindList(owner);
			g_list = reflect::Hold(list);
			if (!list) {
				Report(kNoList, std::format("item list not found in {} - items in a loadout are not marked", ui::Name(owner->GetClass())));
				return;
			}
		}
		std::erase_if(g_rows, [](const Row& r) { return !reflect::Get(r.entry); });
		if (!Watching() && RefreshPending(list)) {
			HideAll();
			return;
		}

		std::vector<Row*> shown;
		std::vector<Key>  keys, unresolved;
		for (auto* entry : Displayed(list)) {
			if (!reflect::Usable(entry)) {
				continue;
			}
			auto it = std::ranges::find_if(g_rows, [entry](const Row& r) { return r.entry.ptr == entry; });
			if (it == g_rows.end()) {
				g_rows.push_back(MakeRow(entry));
				it = std::prev(g_rows.end());
				WatchRows(entry);
			}
			Row& row = *it;
			shown.push_back(&row);
			auto* mark = Live(row.mark);
			if (!mark) {
				continue;
			}
			// rows are pooled and rebound (scrolling, rebuilds): the item and its index are read every frame
			const auto item = reflect::Hold(ItemOf(entry));
			row.key = { item.ptr, item.index, item.ptr ? IndexOf(item.ptr) : -1 };

			// the game's own row code may change a child's visibility: put the dot back to what it should be
			const auto visibility = GetVisibility(mark);
			const bool shownNow = visibility && *visibility != kCollapsed && *visibility != kHidden;
			if (visibility && shownNow != row.marked) {
				SetVisibility(mark, row.marked ? kHitTestInvisible : kCollapsed);
			}

			if (row.key.index < 0) {
				continue;
			}
			keys.push_back(row.key);
			const auto form = FormAt(row.key);
			if (!form) {
				unresolved.push_back(row.key);
				continue;   // the dot keeps its state until the new item is known: no flash after a rebuild
			}
			const bool want = *form != 0 && loadouts::InAnyLoadout(*form);
			if (want != row.marked) {
				SetVisibility(mark, want ? kHitTestInvisible : kCollapsed);
				row.marked = want;
			}
		}

		// TES thread: new rows at once; the loadout set every kRefreshMs (manual equips)
		const ULONGLONG now = GetTickCount64();
		if (!unresolved.empty() && testhread::Installed() && !g_pending.exchange(true)) {
			testhread::Post([fresh = std::move(unresolved), keys = std::move(keys)]() mutable { Resolve(std::move(fresh), std::move(keys)); });
		}
		if (now >= g_nextRefresh && testhread::Installed()) {
			g_nextRefresh = now + kRefreshMs;
			testhread::Post([] { loadouts::RefreshMarks(); });
		}

		if (g_censusAt && now >= g_censusAt) {
			g_censusAt = 0;
			LogCensus(shown);
		}

		// right away until placed (a dot is drawn at the row's end until then), then twice a second
		if (!ShiftKnown() || now >= g_nextMeasure) {
			g_nextMeasure = now + kMeasureMs;
			MeasureShift(shown);
		}
	}
}
