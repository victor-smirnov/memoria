
// Copyright 2011 Victor Smirnov
// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.


#include <memoria/core/tools/stream.hpp>
#include <memoria/core/error.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/strings/format.hpp>

#include <filesystem>

#include <fstream>

#include <cerrno>
#include <cstring>
#include <limits>
#include <stdlib.h>
#include <stdint.h>

namespace memoria {

class FileOutputStreamHandlerImpl: public FileOutputStreamHandler {
    std::filebuf file_;
    bool closed_;


public:
	FileOutputStreamHandlerImpl();
	virtual ~FileOutputStreamHandlerImpl() noexcept;

    Expected<void> open(const char* file_name);


    virtual int32_t bufferSize() {return 0;}

	virtual void flush();

	virtual void close();

	virtual void write(const void* mem, size_t offset, size_t length);

    virtual void write(int8_t value) {
        writeT(value);
    }

    virtual void write(uint8_t value) {
        writeT(value);
    }

    virtual void write(int16_t value) {
        writeT(value);
    }

    virtual void write(uint16_t value) {
        writeT(value);
    }

    virtual void write(int32_t value) {
        writeT(value);
    }

    virtual void write(uint32_t value) {
        writeT(value);
    }

    virtual void write(int64_t value) {
        writeT(value);
    }

    virtual void write(uint64_t value) {
        writeT(value);
    }

    virtual void write(bool value) {
        writeT((int8_t)value);
    }

    virtual void write(float value) {
        writeT(value);
    }

    virtual void write(double value) {
        writeT(value);
    }


private:
    template <typename T>
    void writeT(const T& value) {
        write(&value, 0, sizeof(T));
    }
};



class FileInputStreamHandlerImpl: public FileInputStreamHandler {
    std::filebuf file_;
    bool closed_;

    int64_t size_;

public:
	FileInputStreamHandlerImpl();

	virtual ~FileInputStreamHandlerImpl() noexcept;

    Expected<void> open(const char* file_name);

    virtual int32_t available() {return 0;}
    virtual int32_t bufferSize() {return 0;}

    virtual void close();

	virtual size_t read(void* mem, size_t offset, size_t length);

    virtual int8_t readByte() {
        return readT<int8_t>();
    }

    virtual uint8_t readUByte() {
        return readT<uint8_t>();
    }

    virtual int16_t readShort() {
        return readT<int16_t>();
    }

    virtual uint16_t readUShort() {
        return readT<uint16_t>();
    }

    virtual int32_t readInt() {
        return readT<int32_t>();
    }

    virtual uint32_t readUInt32() {
        return readT<uint32_t>();
    }

    virtual int64_t readInt64() {
        return readT<int64_t>();
    }

    virtual uint64_t readUInt64() {
        return readT<uint64_t>();
    }

    virtual bool readBool() {
        return readT<int8_t>();
    }

    virtual float readFloat() {
        return readT<float>();
    }

    virtual double readDouble() {
        return readT<double>();
    }

private:
    template <typename T>
    T readT()
    {
        T value{};

        if (failed()) {
            return value;
        }

        auto len = read(&value, 0, sizeof(T));

        if (len == sizeof(T)) {
            return value;
        }

        fail(make_error(ErrorCode::END_OF_FILE, "can't read {} bytes: end of file", sizeof(T)));
        return T{};
    }
};


FileOutputStreamHandlerImpl::FileOutputStreamHandlerImpl():
    closed_(true)
{}

Expected<void> FileOutputStreamHandlerImpl::open(const char* file_name)
{
    errno = 0;
    file_.open(file_name, std::ios_base::binary | std::ios_base::out | std::ios_base::trunc);

    if (!file_.is_open()) {
        return make_error(ErrorCode::IO, "can't open file {} for writing: {}", file_name, std::strerror(errno));
    }

    closed_ = false;
    return {};
}

FileOutputStreamHandlerImpl::~FileOutputStreamHandlerImpl() noexcept
{
    if (!closed_)
    {
        file_.close();
    }
}



void FileOutputStreamHandlerImpl::flush() {
    if (file_.pubsync() != 0 && !failed()) {
        fail(make_error(ErrorCode::IO, "can't flush the file: {}", std::strerror(errno)));
    }
}

void FileOutputStreamHandlerImpl::close()
{
    if (!closed_)
    {
        // The buffered tail is written here: its failure is the stream's
        // (review Q-R15: EFBIG/ENOSPC at close was taken as success, and a
        // truncated file renamed over the database).
        errno = 0;
        const bool ok = file_.close() != nullptr;
        closed_ = true;
        if (!ok && !failed()) {
            fail(make_error(ErrorCode::IO, "can't write the file's last bytes: {}", errno ? std::strerror(errno) : "close failed"));
        }
    }
}

void FileOutputStreamHandlerImpl::write(const void* mem, size_t offset, size_t length)
{
    if (failed()) {
        return;
    }

    const char* data = static_cast<const char*>(mem) + offset;
    size_t total_size = file_.sputn(data, length);

    if (total_size != length)
    {
        fail(make_error(ErrorCode::IO, "can't write {} bytes to file: {} written", length, total_size));
    }
}





FileInputStreamHandlerImpl::FileInputStreamHandlerImpl():
    closed_(true), size_(0)
{}

Expected<void> FileInputStreamHandlerImpl::open(const char* file_name)
{
    errno = 0;
    file_.open(file_name, std::ios_base::binary | std::ios_base::in);

    if (!file_.is_open()) {
        return make_error(ErrorCode::IO, "can't open file {} for reading: {}", file_name, std::strerror(errno));
    }

    std::error_code ec;
    auto size = std::filesystem::file_size(file_name, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "can't get the size of file {}: {}", file_name, ec.message());
    }
    size_ = static_cast<int64_t>(size);

    closed_ = false;
    return {};
}

FileInputStreamHandlerImpl::~FileInputStreamHandlerImpl() noexcept
{
    if (!closed_)
    {
        file_.close();
    }
}


void FileInputStreamHandlerImpl::close()
{
    if (!closed_)
    {
        file_.close();
        closed_ = true;
    }
}


size_t FileInputStreamHandlerImpl::read(void* mem, size_t offset, size_t length)
{
    if (failed()) {
        return std::numeric_limits<size_t>::max();
    }

    char* data = static_cast<char*>(mem) + offset;
    size_t size = file_.sgetn (data, length);
    if (size == length) {
        return size;
    }
    // A short read: the stream's failure, so its readers stop (review Q-R15:
    // a truncated file's blocks were deserialized from unread memory).
    fail(make_error(ErrorCode::END_OF_FILE, "can't read {} bytes: {} left in the file", length, size));
    return std::numeric_limits<size_t>::max();
}



Expected<std::unique_ptr<FileOutputStreamHandler>> FileOutputStreamHandler::create(const char* file)
{
    auto handler = std::make_unique<FileOutputStreamHandlerImpl>();
    LOGOS_TRY_VOID(handler->open(file));
    return std::unique_ptr<FileOutputStreamHandler>(std::move(handler));
}

Expected<std::unique_ptr<FileInputStreamHandler>> FileInputStreamHandler::create(const char* file)
{
    auto handler = std::make_unique<FileInputStreamHandlerImpl>();
    LOGOS_TRY_VOID(handler->open(file));
    return std::unique_ptr<FileInputStreamHandler>(std::move(handler));
}

}
