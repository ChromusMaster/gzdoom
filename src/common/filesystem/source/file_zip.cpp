/*
** file_zip.cpp
**
**---------------------------------------------------------------------------
** Copyright 1998-2009 Randy Heit
** Copyright 2005-2023 Christoph Oelckers
** All rights reserved.
**
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions
** are met:
**
** 1. Redistributions of source code must retain the above copyright
**    notice, this list of conditions and the following disclaimer.
** 2. Redistributions in binary form must reproduce the above copyright
**    notice, this list of conditions and the following disclaimer in the
**    documentation and/or other materials provided with the distribution.
** 3. The name of the author may not be used to endorse or promote products
**    derived from this software without specific prior written permission.
**
** THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
** IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
** OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
** IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
** INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
** NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
** DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
** THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
** THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
**---------------------------------------------------------------------------
**
**
*/

#include <time.h>
#include <stdexcept>
#include <cstdint>
#include "w_zip.h"
#include "ancientzip.h"
#include "resourcefile.h"
#include "fs_findfile.h"
#include "fs_swap.h"
#include "fs_stringpool.h"

namespace FileSys {
	using namespace byteswap;

#define BUFREADCOMMENT (0x400)

//-----------------------------------------------------------------------
//
// Returns the byte size of the central directory entry at p (header, name,
// extra field and comment), or 0 if the entry does not fit within [p, end).
// Every untrusted directory entry must pass this check before it is read.
//
//-----------------------------------------------------------------------

// Largest uncompressed entry accepted from a ZIP archive (1.5 GiB).
static constexpr uint64_t ZIP_MAX_ENTRY_SIZE = 1536ull * 1024 * 1024;
// Largest total of uncompressed data accepted from all entries of one archive (1.5 GiB).
static constexpr uint64_t ZIP_MAX_TOTAL_SIZE = 1536ull * 1024 * 1024;
// Entries whose compressed data is larger than this are also checked for compression ratio.
static constexpr uint64_t ZIP_RATIO_CHECK_MIN_COMPRESSED = 50ull * 1024 * 1024;
// Maximum allowed uncompressed/compressed ratio for those large entries.
static constexpr uint64_t ZIP_MAX_RATIO = 100;

static size_t Zip_CentralEntrySize(const char *p, const char *end)
{
	if ((size_t)(end - p) < sizeof(FZipCentralDirectoryInfo)) return 0;
	auto hdr = (const FZipCentralDirectoryInfo *)p;
	size_t total = sizeof(FZipCentralDirectoryInfo) + LittleShort(hdr->NameLength) +
				   LittleShort(hdr->ExtraLength) + LittleShort(hdr->CommentLength);
	return total <= (size_t)(end - p) ? total : 0;
}

//-----------------------------------------------------------------------
//
// Finds the central directory end record in the end of the file.
// Taken from Quake3 source but the file in question is not GPL'ed. ;)
//
//-----------------------------------------------------------------------

static uint32_t Zip_FindCentralDir(FileReader &fin, bool* zip64)
{
	unsigned char buf[BUFREADCOMMENT + 4];
	uint32_t FileSize;
	uint32_t uBackRead;
	uint32_t uMaxBack; // maximum size of global comment
	uint32_t uPosFound=0;

	FileSize = (uint32_t)fin.GetLength();
	uMaxBack = std::min<uint32_t>(0xffff, FileSize);

	uBackRead = 4;
	while (uBackRead < uMaxBack)
	{
		uint32_t uReadSize, uReadPos;
		int i;
		if (uBackRead + BUFREADCOMMENT > uMaxBack) 
			uBackRead = uMaxBack;
		else
			uBackRead += BUFREADCOMMENT;
		uReadPos = FileSize - uBackRead;

		uReadSize = std::min<uint32_t>((BUFREADCOMMENT + 4), (FileSize - uReadPos));

		if (fin.Seek(uReadPos, FileReader::SeekSet) != 0) break;

		if (fin.Read(buf, (int32_t)uReadSize) != (int32_t)uReadSize) break;

		for (i = (int)uReadSize - 3; (i--) > 0;)
		{
			if (buf[i] == 'P' && buf[i+1] == 'K' && buf[i+2] == 5 && buf[i+3] == 6 && !*zip64 && uPosFound == 0)
			{
				*zip64 = false;
				uPosFound = uReadPos + i;
			}
			if (buf[i] == 'P' && buf[i+1] == 'K' && buf[i+2] == 6 && buf[i+3] == 6)
			{
				*zip64 = true;
				uPosFound = uReadPos + i;
				return uPosFound;
			}
		}
	}
	return uPosFound;
}

//==========================================================================
//
// Zip file
//
//==========================================================================

class FZipFile : public FResourceFile
{
	void SetEntryAddress(uint32_t entry) override;

public:
	FZipFile(const char* filename, FileReader& file, StringPool* sp);
	bool Open(LumpFilterInfo* filter, FileSystemMessageFunc Printf);
	FCompressedBuffer GetRawData(uint32_t entry) override;
};

//==========================================================================
//
// Zip file
//
//==========================================================================

FZipFile::FZipFile(const char * filename, FileReader &file, StringPool* sp)
: FResourceFile(filename, file, sp)
{
}

bool FZipFile::Open(LumpFilterInfo* filter, FileSystemMessageFunc Printf)
{
	bool zip64 = false;
	uint32_t centraldir = Zip_FindCentralDir(Reader, &zip64);
	int skipped = 0;

	if (centraldir == 0)
	{
		Printf(FSMessageLevel::Error, "%s: ZIP file corrupt!\n", FileName);
		return false;
	}

	uint64_t dirsize, DirectoryOffset;
	if (!zip64)
	{
		FZipEndOfCentralDirectory info;
		// Read the central directory info.
		Reader.Seek(centraldir, FileReader::SeekSet);
		Reader.Read(&info, sizeof(FZipEndOfCentralDirectory));

		// No multi-disk zips!
		if (info.NumEntries != info.NumEntriesOnAllDisks ||
			info.FirstDisk != 0 || info.DiskNumber != 0)
		{
			Printf(FSMessageLevel::Error, "%s: Multipart Zip files are not supported.\n", FileName);
			return false;
		}
		
		NumLumps = LittleShort(info.NumEntries);
		dirsize = LittleLong(info.DirectorySize);
		DirectoryOffset = LittleLong(info.DirectoryOffset);
	}
	else
	{
		FZipEndOfCentralDirectory64 info;
		// Read the central directory info.
		Reader.Seek(centraldir, FileReader::SeekSet);
		Reader.Read(&info, sizeof(FZipEndOfCentralDirectory64));

		// No multi-disk zips!
		if (info.NumEntries != info.NumEntriesOnAllDisks ||
			info.FirstDisk != 0 || info.DiskNumber != 0)
		{
			Printf(FSMessageLevel::Error, "%s: Multipart Zip files are not supported.\n", FileName);
			return false;
		}
		
		NumLumps = (uint32_t)info.NumEntries;
		dirsize = info.DirectorySize;
		DirectoryOffset = info.DirectoryOffset;
	}
	// Make sure the directory lies entirely within the file before it is read.
	const uint64_t fileSize = (uint64_t)Reader.GetLength();
	if (dirsize > fileSize || DirectoryOffset > fileSize - dirsize ||
		(uint64_t)NumLumps * sizeof(FZipCentralDirectoryInfo) > dirsize)
	{
		Printf(FSMessageLevel::Error, "%s: Central directory corrupted.\n", FileName);
		return false;
	}

	// Load the entire central directory. Too bad that this contains variable length entries...
	void *directory = malloc((size_t)dirsize);
	if (directory == nullptr && dirsize > 0)
	{
		Printf(FSMessageLevel::Error, "%s: Central directory could not be loaded.\n", FileName);
		return false;
	}
	Reader.Seek(DirectoryOffset, FileReader::SeekSet);
	Reader.Read(directory, dirsize);
	const char *dirend = (const char*)directory + (size_t)dirsize;

	char *dirptr = (char*)directory;

	std::string name0, name1;
	bool foundspeciallump = false;
	bool foundprefix = false;

	// Check if all files have the same prefix so that this can be stripped out.
	// This will only be done if there is either a MAPINFO, ZMAPINFO or GAMEINFO lump in the subdirectory, denoting a ZDoom mod.
	if (NumLumps > 1) for (uint32_t i = 0; i < NumLumps; i++)
	{
		size_t entrysize = Zip_CentralEntrySize(dirptr, dirend);
		if (entrysize == 0)  // This directory entry goes beyond the end of the directory.
		{
			free(directory);
			Printf(FSMessageLevel::Error, "%s: Central directory corrupted.\n", FileName);
			return false;
		}
		dirptr += entrysize;
	}

	dirptr = (char*)directory;
	AllocateEntries(NumLumps);
	auto Entry = Entries;
	uint64_t totalUncompressed = 0;
	bool totalExceeded = false;
	for (uint32_t i = 0; i < NumLumps; i++)
	{
		FZipCentralDirectoryInfo *zip_fh = (FZipCentralDirectoryInfo *)dirptr;

		size_t entrysize = Zip_CentralEntrySize(dirptr, dirend);
		if (entrysize == 0)  // This directory entry goes beyond the end of the directory.
		{
			free(directory);
			Printf(FSMessageLevel::Error, "%s: Central directory corrupted.\n", FileName);
			return false;
		}
		int len = LittleShort(zip_fh->NameLength);
		std::string name(dirptr + sizeof(FZipCentralDirectoryInfo), len);
		dirptr += entrysize;

		// skip Directories
		if (name.empty() || (name.back() == '/' && LittleLong(zip_fh->UncompressedSize32) == 0))
		{
			skipped++;
			continue;
		}

		// Ignore unknown compression formats
		zip_fh->Method = LittleShort(zip_fh->Method);
		if (zip_fh->Method != METHOD_STORED &&
			zip_fh->Method != METHOD_DEFLATE &&
			zip_fh->Method != METHOD_LZMA &&
			zip_fh->Method != METHOD_BZIP2 &&
			zip_fh->Method != METHOD_IMPLODE &&
			zip_fh->Method != METHOD_SHRINK &&
			zip_fh->Method != METHOD_XZ)
		{
			Printf(FSMessageLevel::Error, "%s: '%s' uses an unsupported compression algorithm (#%d).\n", FileName, name.c_str(), zip_fh->Method);
			skipped++;
			continue;
		}
		// Also ignore encrypted entries
		zip_fh->Flags = LittleShort(zip_fh->Flags);
		if (zip_fh->Flags & ZF_ENCRYPTED)
		{
			Printf(FSMessageLevel::Error, "%s: '%s' is encrypted. Encryption is not supported.\n", FileName, name.c_str());
			skipped++;
			continue;
		}

		uint32_t UncompressedSize =LittleLong(zip_fh->UncompressedSize32);
		uint32_t CompressedSize = LittleLong(zip_fh->CompressedSize32);
		uint64_t LocalHeaderOffset = LittleLong(zip_fh->LocalHeaderOffset32);
		if (LittleShort(zip_fh->ExtraLength) > 0)
		{
			uint8_t* rawext = (uint8_t*)zip_fh + sizeof(*zip_fh) + LittleShort(zip_fh->NameLength);
			uint32_t ExtraLength = LittleShort(zip_fh->ExtraLength);
			bool tooLarge = false;

			while (ExtraLength >= 4)
			{
				auto zip_64 = (FZipCentralDirectoryInfo64BitExt*)rawext;
				uint32_t BlockLength = LittleShort(zip_64->Length);
				// A block that does not fit in the remaining extra data is malformed. Stop parsing.
				if (BlockLength > ExtraLength - 4) break;
				rawext += BlockLength + 4;
				ExtraLength -= BlockLength + 4;
				if (LittleShort(zip_64->Type) == 1 && BlockLength >= 0x18)
				{
					if (zip_64->CompressedSize > 0x7fffffff || zip_64->UncompressedSize > 0x7fffffff)
					{
						// The file system is limited to 32 bit file sizes;
						Printf(FSMessageLevel::Warning, "%s: '%s' is too large.\n", FileName, name.c_str());
						tooLarge = true;
						break;
					}
					UncompressedSize = (uint32_t)zip_64->UncompressedSize;
					CompressedSize = (uint32_t)zip_64->CompressedSize;
					LocalHeaderOffset = zip_64->LocalHeaderOffset;
				}
			}
			if (tooLarge)
			{
				skipped++;
				continue;
			}
		}

		// Refuse entries whose declared uncompressed size is larger than the limit. The data is read
		// into memory in one piece, so a crafted size would otherwise force a huge allocation (zip bomb).
		if (UncompressedSize > ZIP_MAX_ENTRY_SIZE)
		{
			Printf(FSMessageLevel::Error, "%s: '%s' is larger than the %llu MB limit and was skipped.\n", FileName, name.c_str(), (unsigned long long)(ZIP_MAX_ENTRY_SIZE >> 20));
			skipped++;
			continue;
		}

		// The entry's data must lie entirely within the file.
		if (LocalHeaderOffset > fileSize || CompressedSize > fileSize - LocalHeaderOffset)
		{
			Printf(FSMessageLevel::Error, "%s: '%s' lies outside the file.\n", FileName, name.c_str());
			skipped++;
			continue;
		}

		// Large entries that expand far beyond their compressed size are typical zip bombs.
		if (CompressedSize > ZIP_RATIO_CHECK_MIN_COMPRESSED && UncompressedSize > ZIP_MAX_RATIO * (uint64_t)CompressedSize)
		{
			Printf(FSMessageLevel::Error, "%s: '%s' has a compression ratio above %llu:1 and was skipped.\n", FileName, name.c_str(), (unsigned long long)ZIP_MAX_RATIO);
			skipped++;
			continue;
		}

		// Stop accepting entries once the archive's total uncompressed size would exceed the limit.
		if (totalExceeded || totalUncompressed + UncompressedSize > ZIP_MAX_TOTAL_SIZE)
		{
			if (!totalExceeded) Printf(FSMessageLevel::Error, "%s: total uncompressed size exceeds the %llu MB limit; the remaining entries were skipped.\n", FileName, (unsigned long long)(ZIP_MAX_TOTAL_SIZE >> 20));
			totalExceeded = true;
			skipped++;
			continue;
		}
		totalUncompressed += UncompressedSize;

		Entry->FileName = NormalizeFileName(name.c_str());
		Entry->Length = UncompressedSize;
		// The start of the Reader will be determined the first time it is accessed.
		Entry->Flags = RESFF_FULLPATH | RESFF_NEEDFILESTART;
		Entry->Method = uint8_t(zip_fh->Method);
		if (Entry->Method != METHOD_STORED) Entry->Flags |= RESFF_COMPRESSED;
		if (Entry->Method == METHOD_IMPLODE)
		{
			// for Implode merge the flags into the compression method to make handling in the file system easier and save one variable.
			if ((zip_fh->Flags & 6) == 2) Entry->Method = METHOD_IMPLODE_2;
			else if ((zip_fh->Flags & 6) == 4) Entry->Method = METHOD_IMPLODE_4;
			else if ((zip_fh->Flags & 6) == 6) Entry->Method = METHOD_IMPLODE_6;
			else Entry->Method = METHOD_IMPLODE_0;
		}
		Entry->CRC32 = zip_fh->CRC32;
		Entry->CompressedSize = CompressedSize;
		Entry->Position = LocalHeaderOffset;

		Entry++;

	}
	// Resize the lump record array to its actual size
	NumLumps -= skipped;
	free(directory);

	GenerateHash();
	PostProcessArchive(filter);
	return true;
}

//==========================================================================
//
//
//
//==========================================================================

FCompressedBuffer FZipFile::GetRawData(uint32_t entry)
{
	FCompressedBuffer cbuf;

	if (entry >= NumLumps || Entries[entry].Length == 0)
	{
		cbuf = { 0, 0, METHOD_STORED, 0, 0, nullptr };
	}
	else
	{
		auto& e = Entries[entry];
		cbuf = { e.Length, e.CompressedSize, e.Method, e.CRC32, new char[e.CompressedSize] };
		if (e.Flags & RESFF_NEEDFILESTART) SetEntryAddress(entry);
		Reader.Seek(e.Position, FileReader::SeekSet);
		Reader.Read(cbuf.mBuffer, e.CompressedSize);
	}
	
	return cbuf;
}

//==========================================================================
//
// SetLumpAddress
//
//==========================================================================

void FZipFile::SetEntryAddress(uint32_t entry)
{
	// This file is inside a zip and has not been opened before.
	// Position points to the start of the local file header, which we must
	// read and skip so that we can get to the actual file data.
	FZipLocalFileHeader localHeader;
	int skiplen;

	Reader.Seek(Entries[entry].Position, FileReader::SeekSet);
	Reader.Read(&localHeader, sizeof(localHeader));
	skiplen = LittleShort(localHeader.NameLength) + LittleShort(localHeader.ExtraLength);
	Entries[entry].Position += sizeof(localHeader) + skiplen;
	Entries[entry].Flags &= ~RESFF_NEEDFILESTART;
}

//==========================================================================
//
// File open
//
//==========================================================================

FResourceFile *CheckZip(const char *filename, FileReader &file, LumpFilterInfo* filter, FileSystemMessageFunc Printf, StringPool* sp)
{
	char head[4];

	if (file.GetLength() >= (ptrdiff_t)sizeof(FZipLocalFileHeader))
	{
		file.Seek(0, FileReader::SeekSet);
		file.Read(&head, 4);
		file.Seek(0, FileReader::SeekSet);
		if (!memcmp(head, "PK\x3\x4", 4))
		{
			auto rf = new FZipFile(filename, file, sp);
			if (rf->Open(filter, Printf)) return rf;
			file = rf->Destroy();
		}
	}
	return NULL;
}


}
