#pragma once

// "Unlock all customization items", the item list the game itself unlocks after 2000 matches
// plus everything the shop sells for Fight Money.
// Only runs after the player says yes. Never opens or edits save files: it sets the unlock flags through the
// game's own function and then asks the game to do its normal save.
namespace customize_unlock {

void Initialize();
void RequestFromSettings();   // T7+ Settings row pressed: the prompt opens at the end of this menu frame

} // namespace customize_unlock
