/*  see copyright notice in squirrel.h */
#pragma once

struct SQBlob : public SQStream
{
    SQBlob(SQAllocContext alloc_ctx, SQInteger size)
        : _alloc_ctx(alloc_ctx)
    {
        _size = size;
        _allocated = size;
        _buf = (unsigned char *)sq_malloc(_alloc_ctx, size);
        if (_buf)
            memset(_buf, 0, _size);
        else
            _size = _allocated = 0; // IsValid() reports the failure
        _ptr = 0;
    }

    virtual ~SQBlob() {
        sq_free(_alloc_ctx, _buf, _allocated);
    }

    SQInteger Write(const void *buffer, SQInteger size) override {
        if(size < 0)
            return 0;
        if(!CanAdvance(size)) {
            unsigned char *oldbuf = _buf;
            SQInteger oldallocated = _allocated;
            _buf = nullptr;
            _allocated = 0;
            if(!GrowBufOf(_ptr + size - _size, oldbuf, oldallocated))
                return 0;
            memcpy(&_buf[_ptr], buffer, size);
            sq_free(_alloc_ctx, oldbuf, oldallocated);
            _ptr += size;
            return size;
        }
        memcpy(&_buf[_ptr], buffer, size);
        _ptr += size;
        return size;
    }

    SQInteger Read(void *buffer,SQInteger size) override {
        if(size < 0)
            return 0;
        SQInteger n = size;
        if(!CanAdvance(size)) {
            if((_size - _ptr) > 0)
                n = _size - _ptr;
            else return 0;
        }
        memcpy(buffer, &_buf[_ptr], n);
        _ptr += n;
        return n;
    }

    bool Resize(SQInteger n) {
        if (!Reserve(n))
            return false;

        _size = n;
        if(_ptr > _size)
            _ptr = _size;
        return true;
    }

    bool Reserve(SQInteger n) {
        if (n < 0)
            return false;

        if(n != _allocated) {
            unsigned char *newbuf = (unsigned char *)sq_malloc(_alloc_ctx, n);
            if(!newbuf && n > 0)
                return false;
            memset(newbuf,0,n);
            if(_size > n)
                memcpy(newbuf,_buf,n);
            else
                memcpy(newbuf,_buf,_size);
            sq_free(_alloc_ctx, _buf,_allocated);
            _buf=newbuf;
            _allocated = n;
            if(_ptr > _allocated)
                _ptr = _allocated;
        }
        return true;
    }

    bool GrowBufOf(SQInteger n, unsigned char *srcbuf, SQInteger srcallocated)
    {
        SQInteger newsize = _size + n;
        SQInteger newalloc = srcallocated;
        if(newsize > srcallocated)
            newalloc = newsize > _size * 2 ? newsize : _size * 2;
        unsigned char *newbuf = (unsigned char *)sq_malloc(_alloc_ctx, newalloc);
        if(!newbuf && newalloc > 0) {
            _buf = srcbuf;
            _allocated = srcallocated;
            return false;
        }
        memset(newbuf, 0, newalloc);
        if(_size > 0)
            memcpy(newbuf, srcbuf, _size);
        _buf = newbuf;
        _allocated = newalloc;
        _size = newsize;
        return true;
    }

    bool CanAdvance(SQInteger n) {
        if(n < 0 || n > _size - _ptr)return false;
        return true;
    }

    SQInteger Seek(SQInteger offset, SQInteger origin) override {
        switch(origin) {
            case SQ_SEEK_SET:
                if(offset > _size || offset < 0) return -1;
                _ptr = offset;
                break;
            case SQ_SEEK_CUR:
                if(offset < -_ptr || offset > _size - _ptr) return -1;
                _ptr += offset;
                break;
            case SQ_SEEK_END:
                if(offset > 0 || offset < -_size) return -1;
                _ptr = _size + offset;
                break;
            default: return -1;
        }
        return 0;
    }

    bool IsValid() override {
        return _size == 0 || _buf?true:false;
    }

    bool EOS() override {
        return _ptr == _size;
    }

    SQInteger Flush() override { return 0; }
    SQInteger Tell() override { return _ptr; }
    SQInteger Len() override { return _size; }
    SQUserPointer GetBuf(){ return _buf; }

public:
    SQAllocContext _alloc_ctx;

private:
    SQInteger _size;
    SQInteger _allocated;
    SQInteger _ptr;
    unsigned char *_buf;
};
