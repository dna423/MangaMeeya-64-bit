#pragma once

#include "app_state.h"

#include <memory>
#include <string>
#include <vector>

namespace mm::app {

// 1. Filesystem, Path & Sibling Container Helpers
std::wstring GetExeDirW();
bool IsDirectoryW(const std::wstring& path);
std::wstring GetParentDirW(const std::wstring& path);
std::wstring GetLeafNameW(const std::wstring& path);
std::wstring TrimTrailingSlashesW(std::wstring p);
std::wstring NormalizeFolderKey(const std::wstring& p);
bool IsSameOrAncestorKey(const std::wstring& candNorm, const std::wstring& activeNorm);
std::vector<std::wstring> ListFolderImages(const std::wstring& folder);
std::vector<std::wstring> ListSiblingContainers(const std::wstring& parentDir);
bool IsViewableContainerPath(const std::wstring& path);
void FindAdjacentViewableSiblings(
    const std::vector<std::wstring>& siblings,
    const std::wstring& currentPath,
    std::wstring& outPrev,
    std::wstring& outNext);
std::vector<std::wstring> ListSiblingFolders(const std::wstring& parentDir);
bool ReadWholeFileBytesMain(const std::wstring& path, std::vector<uint8_t>& out);

// 2. Cold-Launch Parallel Preload Worker (called from wWinMain)
void RunEarlyPreloadWorker(
    ViewerApp& app,
    std::shared_ptr<EarlyPreloadState> preload,
    std::wstring targetCopy,
    int maxEdge);

} // namespace mm::app
