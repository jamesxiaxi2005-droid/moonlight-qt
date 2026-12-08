#pragma once

#include <QtGlobal>

struct SDL_Window;

// The Windows taskbar's own progress bar, drawn on the stream window's button.
//
// Why not a toast: a toast is one more window competing with the stream for
// attention and it can only say what its last line said. The taskbar draws
// while the transfer runs, stays visible when the stream window is behind
// something else, and clears itself when the copy ends.
//
// Every other platform gets the no-op implementation, so call sites need no
// #ifdef and no platform can forget to clear a stale bar.
namespace TaskbarProgress {

// Begins a determinate bar. Safe to call repeatedly.
void begin(SDL_Window* window);

// Reports how far the copy has come. A host that over-reports is clamped.
void update(SDL_Window* window, qint64 done, qint64 total);

// Clears the bar. Must run when a copy finishes or fails, or a paused bar
// stays on the button until the app exits.
void end(SDL_Window* window);

} // namespace TaskbarProgress
