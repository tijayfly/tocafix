#pragma once
#include <windows.h>
#include <cstddef>

// Memory transactions over the game's own memory (engine.cpp's interpolated draws).
//
// Begin() makes every page the game owns read-only: its data section, its memory pool, the C runtime heap(s)
// it created and the blocks it VirtualAlloc'd. The first write to each page during the transaction faults;
// a vectored exception handler copies the page aside and makes it writable again. End() puts every copied
// page back, so whatever the game (or anything else) wrote in between is undone exactly, heap and pool
// bookkeeping included. Keep() abandons the rollback (all writes so far stay) for calls whose effects live
// outside memory (file reads, freeing process-heap blocks, texture uploads).
namespace txn {
void Install();                          // exception handler + tracking hooks; call once at startup
void NoteVirtualAlloc(void* p, SIZE_T n, DWORD type);
void NoteVirtualFree(void* p, DWORD type);
void NoteHeapCreate(HANDLE h);
void Refresh();                          // rebuild the region list (outside a transaction)
bool Begin(int channel = 0);              // channels keep separate "hot page" lists
void Keep(const char* why);              // stop protecting now, keep every write (safe at any point)
bool Active();
struct Result { bool rolledBack; int pages; int hot; const char* keptWhy; };
Result End();
size_t ProtectedBytes();
// Record mode: Begin(), let the game run, EndRecord() keeps all its writes but remembers what each written page
// held before (the undo log). ApplyUndo() temporarily puts those old contents back (e.g. the state before the
// game drew its 3D views), RevertUndo() returns to the current state.
bool EndRecord(const char** why);
bool HaveUndo();
int UndoPages();
void ApplyUndo();
void RevertUndo();
void DropUndo();
}
