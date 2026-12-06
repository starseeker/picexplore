#include "module.h"
#include <stdint.h>

namespace {
constexpr uint64_t JBIG2_MAX_ALLOC_BYTES = 128ULL * 1024 * 1024;
}

void* JBig2Module::JBig2_Malloc(FX_DWORD dwSize)
{
	if (dwSize == 0 || static_cast<uint64_t>(dwSize) > JBIG2_MAX_ALLOC_BYTES) {
		return nullptr;
	}
	return malloc(static_cast<size_t>(dwSize));
}

void* JBig2Module::JBig2_Malloc2(FX_DWORD num, FX_DWORD dwSize)
{
	const uint64_t total = static_cast<uint64_t>(num) * static_cast<uint64_t>(dwSize);
	if (total == 0 || total > JBIG2_MAX_ALLOC_BYTES) {
		return nullptr;
	}
	return malloc(static_cast<size_t>(total));
}

void* JBig2Module::JBig2_Malloc3(FX_DWORD num, FX_DWORD dwSize, FX_DWORD dwSize2)
{
	const uint64_t prod = static_cast<uint64_t>(num) * static_cast<uint64_t>(dwSize);
	if (prod == 0 || prod > JBIG2_MAX_ALLOC_BYTES) {
		return nullptr;
	}
	const uint64_t total = prod * static_cast<uint64_t>(dwSize2);
	if (total == 0 || total > JBIG2_MAX_ALLOC_BYTES) {
		return nullptr;
	}
	return malloc(static_cast<size_t>(total));
}

void* JBig2Module::JBig2_Realloc(FX_LPVOID pMem, FX_DWORD dwSize)
{
	if (static_cast<uint64_t>(dwSize) > JBIG2_MAX_ALLOC_BYTES) {
		return nullptr;
	}
	return realloc(pMem, static_cast<size_t>(dwSize));
}

void JBig2Module::JBig2_Free(FX_LPVOID pMem)
{
	free(pMem);
}

void JBig2Module::JBig2_Assert(FX_INT32 nExpression)
{
	(void)nExpression;
}

void JBig2Module::JBig2_Error(FX_LPCSTR format, ...)
{
}

void JBig2Module::JBig2_Warn(FX_LPCSTR format, ...)
{
}

void JBig2Module::JBig2_Log(FX_LPCSTR format, ...)
{
}
