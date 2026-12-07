#pragma once

// Detects the inventory menu, and the barter / container menu's player side, by polling. Hands every inventory widget
// to loadoutbar::Prepare and reports open / close to loadoutbar::OnInventory and loadoutmarks::OnMenu. Game thread only.

namespace inventorymenu
{
	void Tick();   // every frame; does work every 50 ms and only scans while a menu is up
}
