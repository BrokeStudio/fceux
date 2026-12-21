#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class RainbowFsTarget : uint8_t
{
	EspFlash = 0,
	SdCard = 1
};

static constexpr uint64_t ESP_FLASH_SIZE = 0x200000; // 2 MiB
static constexpr uint64_t SD_CARD_SIZE = 0x100000000ULL; // 4 GiB

struct RainbowFsFile
{
	std::string path;
	std::vector<uint8_t> data;
};

struct RainbowFsImage
{
	RainbowFsTarget target = RainbowFsTarget::EspFlash;
	std::vector<RainbowFsFile> files;
	std::vector<std::string> folders;

	RainbowFsFile* FindFile(const std::string& path);
	const RainbowFsFile* FindFile(const std::string& path) const;
	bool HasDirectory(const std::string& path) const;
	uint64_t GetUsedSize() const;
	bool RemoveFile(const std::string& path);
	void Clear();
};

class RainbowFs
{
public:
	static bool IsValidPath(const std::string& path);
	static bool Load(const std::string& imagePath, RainbowFsTarget expectedTarget, uint64_t maximumImageSize, RainbowFsImage& image, std::string& error);
	static bool Save(const std::string& imagePath, const RainbowFsImage& image, std::string& error);
};
