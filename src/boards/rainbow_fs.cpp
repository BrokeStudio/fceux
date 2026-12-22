#include "rainbow_fs.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <set>
#include <utility>

namespace
{
	constexpr uint8_t ImageVersion = 0;
	constexpr uint32_t FileDataMaxLength = 0x7fffffff;

	std::string NormalizePathForComparison(std::string path, RainbowFsTarget target)
	{
		if(target == RainbowFsTarget::SdCard) {
			for(char& character : path) {
				if(character >= 'a' && character <= 'z') character = static_cast<char>(character - 'a' + 'A');
			}
		}
		return path;
	}

	bool HasFileParent(const std::string& path, const std::set<std::string>& filePaths)
	{
		for(size_t slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1)) {
			if(filePaths.count(path.substr(0, slash)) != 0) return true;
		}
		return false;
	}

	bool ValidateImage(const RainbowFsImage& image, RainbowFsTarget target, std::string& error)
	{
		std::set<std::string> locations;
		std::set<std::string> filePaths;
		for(const std::string& folder : image.folders) {
			std::string comparisonPath = NormalizePathForComparison(folder, target);
			if(!RainbowFs::IsValidPath(folder) || !locations.insert(comparisonPath).second) {
				error = "invalid or conflicting folder path: " + folder;
				return false;
			}
		}
		for(const RainbowFsFile& file : image.files) {
			std::string comparisonPath = NormalizePathForComparison(file.path, target);
			if(!RainbowFs::IsValidPath(file.path) || file.data.size() > FileDataMaxLength || !locations.insert(comparisonPath).second) {
				error = "invalid or conflicting file entry: " + file.path;
				return false;
			}
			filePaths.insert(std::move(comparisonPath));
		}
		for(const std::string& location : locations) {
			if(HasFileParent(location, filePaths)) {
				error = "entry is below a file path: " + location;
				return false;
			}
		}
		return true;
	}

	bool ReadByte(std::istream& image, uint8_t& value)
	{
		int byte = image.get();
		if(byte == EOF) return false;
		value = static_cast<uint8_t>(byte);
		return true;
	}

	bool ReadU32(std::istream& image, uint32_t& value)
	{
		value = 0;
		for(int index = 0; index < 4; index++) {
			uint8_t byte;
			if(!ReadByte(image, byte)) return false;
			value = (value << 8) | byte;
		}
		return true;
	}

	bool ReadPath(std::istream& image, std::string& path)
	{
		uint8_t length;
		if(!ReadByte(image, length) || length == 0 || length > MANUAL_MAX_PATH_LENGTH) return false;
		path.resize(length);
		image.read(&path[0], static_cast<std::streamsize>(path.size()));
		return static_cast<bool>(image) && RainbowFs::IsValidPath(path);
	}

	void WriteU32(std::ostream& image, uint32_t value)
	{
		image.put(static_cast<char>((value >> 24) & 0xff));
		image.put(static_cast<char>((value >> 16) & 0xff));
		image.put(static_cast<char>((value >> 8) & 0xff));
		image.put(static_cast<char>(value & 0xff));
	}

	void WritePath(std::ostream& image, const std::string& path)
	{
		image.put(static_cast<char>(path.size()));
		image.write(path.data(), static_cast<std::streamsize>(path.size()));
	}
}

bool RainbowFs::IsValidPath(const std::string& path)
{
	if(path.size() < 2 || path.size() > MANUAL_MAX_PATH_LENGTH || path.front() != '/' || path.back() == '/') return false;

	size_t position = 1;
	while(position < path.size()) {
		size_t componentStart = position;
		while(position < path.size() && path[position] != '/') {
			unsigned char character = static_cast<unsigned char>(path[position]);
			if(!(
				(character >= 'A' && character <= 'Z') ||
				(character >= 'a' && character <= 'z') ||
				(character >= '0' && character <= '9') ||
				character == '_' || character == '-' || character == '.'
				)) return false;
			position++;
		}

		size_t componentLength = position - componentStart;
		if(componentLength == 0 || componentLength > MANUAL_MAX_FILENAME_LENGTH) return false;
		std::string component = path.substr(componentStart, componentLength);
		if(component == "." || component == ".." || component.back() == '.') return false;
		if(position < path.size()) position++;
	}
	return true;
}


bool RainbowFs::Load(const std::string& imagePath, RainbowFsTarget expectedTarget, uint64_t maximumImageSize, RainbowFsImage& image, std::string& error)
{
	std::ifstream stream(imagePath, std::ios::binary | std::ios::ate);
	if(!stream) {
		error = "could not open image";
		return false;
	}
	std::streamoff imageSize = stream.tellg();
	if(imageSize < 0 || static_cast<uint64_t>(imageSize) > maximumImageSize) {
		error = "image is larger than the target drive";
		return false;
	}
	stream.seekg(0, std::ios::beg);

	constexpr uint8_t signature[] = { 'R', 'N', 'B', 'W', 'F', 'S', 0x1a };
	for(uint8_t expected : signature) {
		uint8_t actual;
		if(!ReadByte(stream, actual) || actual != expected) {
			error = "invalid image signature";
			return false;
		}
	}
	uint8_t version;
	uint8_t target;
	if(!ReadByte(stream, version) || version != ImageVersion) {
		error = "unsupported image version";
		return false;
	}
	if(!ReadByte(stream, target) || target != static_cast<uint8_t>(expectedTarget)) {
		error = "image target does not match its drive";
		return false;
	}

	RainbowFsImage parsed;
	parsed.target = expectedTarget;
	while(true) {
		uint8_t marker;
		if(!ReadByte(stream, marker)) {
			error = "missing image end marker";
			return false;
		}
		if(marker == 0xff) {
			if(stream.peek() != EOF) {
				error = "data follows the image end marker";
				return false;
			}
			break;
		}

		uint8_t arrow;
		if(!ReadByte(stream, arrow) || arrow != '>') {
			error = "unknown or truncated entry marker";
			return false;
		}
		if(marker == 'D') {
			std::string path;
			if(!ReadPath(stream, path)) {
				error = "invalid or truncated folder entry";
				return false;
			}
			parsed.folders.push_back(std::move(path));
		} else if(marker == 'F') {
			uint32_t dataSize;
			RainbowFsFile file;
			if(!ReadU32(stream, dataSize) || dataSize > FileDataMaxLength || !ReadPath(stream, file.path)) {
				error = "invalid or truncated file entry";
				return false;
			}
			std::streampos dataPosition = stream.tellg();
			if(dataPosition < 0 || dataPosition > imageSize || static_cast<uint64_t>(imageSize - dataPosition) < dataSize) {
				error = "truncated file data";
				return false;
			}
			file.data.resize(dataSize);
			if(dataSize != 0) stream.read(reinterpret_cast<char*>(file.data.data()), static_cast<std::streamsize>(dataSize));
			if(!stream) {
				error = "truncated file data";
				return false;
			}
			parsed.files.push_back(std::move(file));
		} else {
			error = "unknown entry marker";
			return false;
		}
	}

	if(!ValidateImage(parsed, expectedTarget, error)) return false;
	image = std::move(parsed);
	return true;
}

bool RainbowFs::Save(const std::string& imagePath, const RainbowFsImage& image, std::string& error)
{
	if(!ValidateImage(image, image.target, error)) return false;

	const std::string temporary = imagePath + ".tmp";
	{
		std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
		if(!stream) {
			error = "could not open temporary image";
			return false;
		}
		stream.write("RNBWFS", 6);
		stream.put(static_cast<char>(0x1a));
		stream.put(static_cast<char>(ImageVersion));
		stream.put(static_cast<char>(image.target));
		for(const std::string& folder : image.folders) {
			stream.put('D');
			stream.put('>');
			WritePath(stream, folder);
		}
		for(const RainbowFsFile& file : image.files) {
			stream.put('F');
			stream.put('>');
			WriteU32(stream, static_cast<uint32_t>(file.data.size()));
			WritePath(stream, file.path);
			if(!file.data.empty()) stream.write(reinterpret_cast<const char*>(file.data.data()), static_cast<std::streamsize>(file.data.size()));
		}
		stream.put(static_cast<char>(0xff));
		stream.close();
		if(!stream) {
			std::remove(temporary.c_str());
			error = "could not write temporary image";
			return false;
		}
	}

	const std::string backup = imagePath + ".bak";
	// On Windows rename cannot replace an existing backup.
	if(std::remove(backup.c_str()) != 0 && errno != ENOENT) {
		std::remove(temporary.c_str());
		error = "could not remove the previous backup";
		return false;
	}
	const bool backedUp = std::rename(imagePath.c_str(), backup.c_str()) == 0;
	if(!backedUp && errno != ENOENT) {
		std::remove(temporary.c_str());
		error = "could not back up the previous image";
		return false;
	}
	if(std::rename(temporary.c_str(), imagePath.c_str()) != 0) {
		error = "could not replace the image";
		if(backedUp && std::rename(backup.c_str(), imagePath.c_str()) != 0) {
			error += "; previous image retained in " + backup;
		}
		std::remove(temporary.c_str());
		return false;
	}
	return true;
}

RainbowFsFile* RainbowFsImage::FindFile(const std::string& path)
{
	for(RainbowFsFile& file : files) {
		if(NormalizePathForComparison(file.path, target) == NormalizePathForComparison(path, target)) return &file;
	}
	return nullptr;
}

const RainbowFsFile* RainbowFsImage::FindFile(const std::string& path) const
{
	for(const RainbowFsFile& file : files) {
		if(NormalizePathForComparison(file.path, target) == NormalizePathForComparison(path, target)) return &file;
	}
	return nullptr;
}

bool RainbowFsImage::HasFile(const std::string& path) const
{
	return FindFile(path) != nullptr;
}

bool RainbowFsImage::HasDirectory(const std::string& path) const
{
	std::string normalized = path;
	if(normalized.empty()) return false;
	if(normalized.size() > 1 && normalized.back() == '/') normalized.pop_back();
	if(normalized == "/") return true;
	std::string comparison = NormalizePathForComparison(normalized, target);
	std::string prefix = comparison + "/";
	for(const std::string& folder : folders) {
		std::string candidate = NormalizePathForComparison(folder, target);
		if(candidate == comparison || candidate.compare(0, prefix.size(), prefix) == 0) return true;
	}
	for(const RainbowFsFile& file : files) {
		std::string candidate = NormalizePathForComparison(file.path, target);
		if(candidate.compare(0, prefix.size(), prefix) == 0) return true;
	}
	return false;
}

uint64_t RainbowFsImage::GetUsedSize() const
{
	// Signature, version, target and end marker.
	uint64_t size = 10;
	for(const std::string& folder : folders) {
		// Entry marker, path length and path.
		size += 3 + folder.size();
	}
	for(const RainbowFsFile& file : files) {
		// Entry marker, data length, path length, path and data.
		size += 7 + file.path.size() + file.data.size();
	}
	return size;
}

bool RainbowFsImage::RemoveFile(const std::string& path)
{
	std::string comparison = NormalizePathForComparison(path, target);
	for(auto file = files.begin(); file != files.end(); ++file) {
		if(NormalizePathForComparison(file->path, target) == comparison) {
			files.erase(file);
			return true;
		}
	}
	return false;
}

void RainbowFsImage::Clear()
{
	files.clear();
	folders.clear();
}
