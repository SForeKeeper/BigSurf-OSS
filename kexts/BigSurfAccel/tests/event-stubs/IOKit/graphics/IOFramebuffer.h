#pragma once
class IOFramebuffer { public: int releases = 0; void release() { ++releases; } };
