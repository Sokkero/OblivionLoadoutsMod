// SPDX-License-Identifier: GPL-3.0-or-later
// Class path and the visibility-based open check from Menus Revamped by cfa911 (see NOTICE.md).

#include "ui/InventoryMenu.h"

#include "Reflect.h"
#include "ui/LoadoutBar.h"
#include "ui/LoadoutMarks.h"
#include "ui/UiCall.h"
#include "ui/UiWidgets.h"

namespace inventorymenu
{
	namespace
	{
		constexpr const wchar_t* kClassPath = L"/Game/UI/Original/GameMenuLayer/Inventory/WBP_OriginalMenu_Inventory.WBP_OriginalMenu_Inventory_C";
		// the barter and container menu (one widget); its player side is cont_give_maincontent (path and name from Menus Revamped)
		constexpr const wchar_t* kTradePath = L"/Game/UI/Modern/GameMenuLayer/Container_Inventory/WBP_ModernMenu_Container.WBP_ModernMenu_Container_C";
		constexpr ULONGLONG      kPollMs = 50;

		reflect::Handle g_open, g_trade;   // the inventory on screen; the barter / container menu's player side on screen
		ULONGLONG       g_nextPoll = 0;

		bool InMenuMode()
		{
			auto* im = RE::InterfaceManager::GetInstance(false, false);
			return im && im->menuMode != 1;   // 1 = gameplay
		}

		// Prepares every live inventory widget (the game often creates a new one per open, and the row must exist
		// before it fades in) and returns the one on screen, if any.
		UE::UObject* ScanAndPrepare()
		{
			auto* cls = ui::Class(kClassPath);   // only loaded after the first open
			if (!cls) {
				return nullptr;
			}
			UE::UObject* shown = nullptr;
			for (auto* inst : reflect::Instances(cls)) {
				if (reflect::Usable(inst)) {
					loadoutbar::Prepare(inst);
					if (!shown && ui::ShownOnScreen(inst)) {
						shown = inst;
					}
				}
			}
			return shown;
		}

		// the player's side of the barter / container menu, when on screen
		UE::UObject* FindPlayerSide()
		{
			auto* cls = ui::Class(kTradePath);   // only loaded after the first open
			if (!cls) {
				return nullptr;
			}
			for (auto* inst : reflect::Instances(cls)) {
				if (reflect::Usable(inst) && ui::ShownOnScreen(inst)) {
					auto* side = ui::FindInTree(inst, "cont_give_maincontent");
					return side && ui::ShownOnScreen(side) ? side : nullptr;
				}
			}
			return nullptr;
		}
	}

	void Tick()
	{
		const ULONGLONG now = GetTickCount64();
		if (now < g_nextPoll) {
			return;
		}
		g_nextPoll = now + kPollMs;
		if (!reflect::SelfCheck()) {
			return;
		}
		UE::UObject* was = reflect::Get(g_open);
		UE::UObject* wasTrade = reflect::Get(g_trade);
		UE::UObject* shown = nullptr;
		UE::UObject* trade = nullptr;
		if (InMenuMode()) {
			shown = was && reflect::Usable(was) && ui::ShownOnScreen(was) ? was : ScanAndPrepare();
			if (!shown) {
				trade = wasTrade && reflect::Usable(wasTrade) && ui::ShownOnScreen(wasTrade) ? wasTrade : FindPlayerSide();
			}
		}
		if (shown != was) {
			g_open = reflect::Hold(shown);
			loadoutbar::OnInventory(shown);
		}
		if (shown != was || trade != wasTrade) {
			g_trade = reflect::Hold(trade);
			loadoutmarks::OnMenu(shown ? shown : trade, shown ? loadoutmarks::Menu::kInventory : loadoutmarks::Menu::kTrade);
		}
	}
}
