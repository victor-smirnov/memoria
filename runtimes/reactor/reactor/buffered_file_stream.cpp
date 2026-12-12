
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
#include <memoria/core/strings/string.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/reactor/file.hpp>


#include <fstream>

#include <stdlib.h>
#include <stdint.h>

namespace memoria {
namespace reactor {

class BufferedFileOutputStreamHandlerImpl: public FileOutputStreamHandler {
    File file_;
    uint64_t position_{};

public:
    explicit BufferedFileOutputStreamHandlerImpl(File file);
	virtual ~BufferedFileOutputStreamHandlerImpl() noexcept;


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



class BufferedFileInputStreamHandlerImpl: public FileInputStreamHandler {
    File file_;
    uint64_t position_{};

public:
    explicit BufferedFileInputStreamHandlerImpl(File file);

	virtual ~BufferedFileInputStreamHandlerImpl() noexcept;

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

        if (!failed()) {
            fail(make_error(ErrorCode::END_OF_FILE, "can't read {} bytes from {}: end of file", sizeof(T), file_.path().string()));
        }
        return T{};
    }
};
    

BufferedFileOutputStreamHandlerImpl::BufferedFileOutputStreamHandlerImpl(File file):
    file_(std::move(file))
{
}

BufferedFileOutputStreamHandlerImpl::~BufferedFileOutputStreamHandlerImpl() noexcept
{
}



void BufferedFileOutputStreamHandlerImpl::flush()
{
    if (auto res = file_.fsync(); !res) {
        fail(std::move(res.error()));
    }
}

void BufferedFileOutputStreamHandlerImpl::close()
{
    if (auto res = file_.close(); !res) {
        fail(std::move(res.error()));
    }
}

void BufferedFileOutputStreamHandlerImpl::write(const void* mem, size_t offset, size_t length)
{
    if (failed()) {
        return;
    }

    // A short write is continued (M-R5: it was an error); one that writes
    // nothing is.
    const uint8_t* data = static_cast<const uint8_t*>(mem) + offset;
    size_t done = 0;
    while (done < length) {
        auto written = file_.write(data + done, position_, length - done);
        if (!written) {
            fail(std::move(written.error()));
            return;
        }
        if (*written == 0) {
            fail(make_error(ErrorCode::IO, "can't write {} bytes to file {}: {} written", length, file_.path().string(), done));
            return;
        }
        position_ += *written;
        done += *written;
    }
}





BufferedFileInputStreamHandlerImpl::BufferedFileInputStreamHandlerImpl(File file):
    file_(std::move(file))
{
}

BufferedFileInputStreamHandlerImpl::~BufferedFileInputStreamHandlerImpl() noexcept
{
}


void BufferedFileInputStreamHandlerImpl::close()
{
    if (auto res = file_.close(); !res) {
        fail(std::move(res.error()));
    }
}


size_t BufferedFileInputStreamHandlerImpl::read(void* mem, size_t offset, size_t length)
{
    if (failed()) {
        return 0;
    }

    uint8_t* data = static_cast<uint8_t*>(mem) + offset;
    auto size = file_.read(data, position_, length);
    if (!size) {
        fail(std::move(size.error()));
        return 0;
    }

    position_ += *size;

    return *size;
}


}

Expected<std::unique_ptr<FileOutputStreamHandler>> FileOutputStreamHandler::create_buffered(const std::filesystem::path& file)
{
    // TRUNCATE: a longer file kept its old tail after the stream (M-R5).
    LOGOS_TRY(auto ff, reactor::open_buffered_file(file, reactor::FileFlags::WRONLY | reactor::FileFlags::CREATE | reactor::FileFlags::TRUNCATE));
    return std::unique_ptr<FileOutputStreamHandler>(std::make_unique<reactor::BufferedFileOutputStreamHandlerImpl>(std::move(ff)));
}

Expected<std::unique_ptr<FileInputStreamHandler>> FileInputStreamHandler::create_buffered(const std::filesystem::path& file)
{
    LOGOS_TRY(auto ff, reactor::open_buffered_file(file, reactor::FileFlags::RDONLY));
    return std::unique_ptr<FileInputStreamHandler>(std::make_unique<reactor::BufferedFileInputStreamHandlerImpl>(std::move(ff)));
}
    
    
}
