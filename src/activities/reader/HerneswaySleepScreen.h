#pragma once

#include <string>

class GfxRenderer;

// The Hernesway sleep screen. The reader sets the card as the device goes to
// sleep (prepareForSleep); SleepActivity draws it in the same boot.
namespace hernesway_sleep {

// The reading's header lines (Day and place; time and weather), or the end-of-day title alone.
void setCard(std::string first, std::string second);
void clearCard();
// True when a card is set.
bool available();
// Draws the card. Returns false, drawing nothing, when no card is set.
bool render(GfxRenderer& renderer);

}  // namespace hernesway_sleep
