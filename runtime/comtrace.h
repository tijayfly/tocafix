#pragma once
// Diagnostic proxy layer for DirectDraw / Direct3D (DX5): the game gets proxy objects that log calls and forward
// them to the real system objects. Built to inventory exactly what the game uses before our D3D11 layer
// replaces it, and the proxy plumbing (identity, wrap/unwrap of interface arguments) is the base for that layer.
void* ComTraceWrapDD(void* realDD);  // wrap the IDirectDraw* from DirectDrawCreate; returns the proxy to hand out
void ComTraceSummary();               // write per-method call counts to the log
