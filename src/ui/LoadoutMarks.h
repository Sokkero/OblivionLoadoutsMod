#pragma once

// A small brown dot left of the item icon of every inventory row whose item is part of a loadout
// (loadouts::InAnyLoadout): in the inventory and on the player's side of the barter / container menu. Game thread only.
//
// Each row (WBP_OriginalMenu_InventoryEntry) gets one Border, appended to its inv_entry_horizontal box with a negative
// left padding as wide as the dot: it takes no room, so no column moves. A render translation, measured from a shown dot
// and the row's icon (a WBP_OriginalMenu_InventoryIconEntry; inv_entry_name when there is none), puts it just left of the
// icon. Rows are pooled by the list view and rebound on scrolling: every frame each shown row's item and its
// InventoryIndex are read (UserObjectListEntryLibrary::GetListItemObject, GetInventoryIndex), the TES thread resolves
// the indices to the player's forms, and each dot is shown or collapsed. A rebuilt list (every switch, every trade)
// hands its items to other rows while it paints, after all of that: the row class's OnListItemObjectSet is watched
// through a ProcessEvent vtable entry swap (it chains with Menus Revamped's), so a row's dot follows its new item before
// it is drawn.

namespace loadoutmarks
{
	enum class Menu
	{
		kInventory,
		kTrade,   // the barter / container menu's player side
	};

	void OnMenu(UE::UObject* a_owner, Menu a_menu);   // the shown list's owner changed; nullptr = none shown
	void Tick();                                      // every frame
	void LateTick();                                  // every frame after UEngine::Tick: hides the dots while the list refreshes (no hook only)
}
