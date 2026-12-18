#pragma once
class OSString { public: const char *s; const char *getCStringNoCopy() const { return s; } };
class OSSymbol : public OSString { public: explicit OSSymbol(const char *v) { s = v; } };
