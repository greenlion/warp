// $Id$
// Author: John Wu <John.Wu at ACM.org>
//         Lawrence Berkeley National Laboratory
// Copyright (c) 2000-2022 Univeristy of California
//
// Purpose:
// This file contains an implementation of the fileManager used by IBIS.
//
// Note:
// use malloc and realloc to manage memory when the file content is
// actually in memory.  The main reason for doing so is to avoid malloc for
// resizing.  This may potentially cause problems with memory allocation
// through the new operator provided by the C++ compiler.
//
#if defined(_WIN32) && defined(_MSC_VER)
#pragma warning(disable:4786)   // some identifier longer than 256 characters
#endif
#include "fileManager.h"
#include <thread>
#include "resource.h"
#include "array_t.h"

#include <typeinfo>     // typeid
#include <string>       // std::string
#include <stdio.h>      // fopen, fread, remove
#include <stdlib.h>     // malloc, free
#include <sys/stat.h>   // stat, open
#include <time.h>
#include <stdexcept>    // std::runtime_error
#include <iomanip>      // std::setprecision
#include <algorithm>    // std::sort
#include <atomic>
#include <chrono>

#if defined(HAVE_SYS_SYSCTL) || defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/sysctl.h> // sysctl
#endif

#if defined(_WIN32) && defined(_MSC_VER)
#  include <windows.h>
#  include <psapi.h>    // GetPerformanceInfo, struct PERFORMANCE_INFORMATION
#elif HAVE_MMAP
#  include <sys/mman.h> // mmap
#endif
#if defined(unix) && !defined(_WIN32)
#include <sys/resource.h>       // getrlimit
#endif

// initialize static varialbes (class members) of fileManager
time_t ibis::fileManager::hbeat = 0;
uint64_t ibis::fileManager::maxBytes = 0;
uint32_t ibis::fileManager::pagesize = 8192;
unsigned int ibis::fileManager::maxOpenFiles = 0;
ibis::util::sharedInt64 ibis::fileManager::totalBytes;

// default to about 256 MB
#define _FASTBIT_DEFAULT_MEMORY_SIZE 256*1024*1024

// explicit instantiation required
template int ibis::fileManager::getFile<uint64_t>
(char const*, array_t<uint64_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<int64_t>
(char const*, array_t<int64_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<uint32_t>
(char const*, array_t<uint32_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<int32_t>
(char const*, array_t<int32_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<uint16_t>
(char const*, array_t<uint16_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<int16_t>
(char const*, array_t<int16_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<char>
(char const*, array_t<char>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<signed char>
(char const*, array_t<signed char>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<unsigned char>
(char const*, array_t<unsigned char>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<ibis::rid_t>
(char const*, array_t<ibis::rid_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<float>
(char const*, array_t<float>&, ACCESS_PREFERENCE);
template int ibis::fileManager::getFile<double>
(char const*, array_t<double>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<uint64_t>
(char const*, array_t<uint64_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<int64_t>
(char const*, array_t<int64_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<uint32_t>
(char const*, array_t<uint32_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<int32_t>
(char const*, array_t<int32_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<uint16_t>
(char const*, array_t<uint16_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<int16_t>
(char const*, array_t<int16_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<char>
(char const*, array_t<char>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<signed char>
(char const*, array_t<signed char>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<unsigned char>
(char const*, array_t<unsigned char>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<ibis::rid_t>
(char const*, array_t<ibis::rid_t>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<float>
(char const*, array_t<float>&, ACCESS_PREFERENCE);
template int ibis::fileManager::tryGetFile<double>
(char const*, array_t<double>&, ACCESS_PREFERENCE);

// A file that getFile returns is only protected from being removed from the
// cache (flushDir, flushFile, unload) by the references that the users hold.
// The raw getFile hands out a pointer after it released the mutex of the
// file manager, and the user takes its reference some time later (array_t
// does that in its constructor).  If another thread removes the files of a
// directory in between, it finds the file unused and deletes it, and the
// user uses a deleted object.  The callers that ask for it (the array_t
// versions of getFile) get a reference that is taken while the mutex is
// held, and drop it again when their own reference is in place.
namespace {
thread_local int fbPinRequest = 0;
thread_local bool fbPinned = false;
inline void pinForCaller(ibis::fileManager::storage* st) {
    if (fbPinRequest != 0 && st != 0) {
        st->beginUse();
        fbPinned = true;
    }
}
}

// time to wait for other threads to unload files in use
#ifndef FASTBIT_MAX_WAIT_TIME
#if defined(DEBUG) || defined(_DEBUG)
#define FASTBIT_MAX_WAIT_TIME 1
#else
#define FASTBIT_MAX_WAIT_TIME 12
#endif
#endif

/// Given a file name, place the content in an array_t<T>.  This function
/// waits for memory to become available if there is enough memory to read
/// the file content into memory.  The compiler macro FASTBIT_MAX_WAIT_TIME
/// defines the maximum amount of time (in seconds) it may wait.
///
/// The return value is zero (0) if the function is successful, otherwise
/// returns a non-zero value.
template <typename T>
int ibis::fileManager::getFile(const char* name, array_t<T>& arr,
                               ACCESS_PREFERENCE pref) {
    int ierr;
    try {
        storage *st = 0;
        fbPinRequest = 1;
        fbPinned = false;
        ierr = getFile(name, &st, pref);
        fbPinRequest = 0;
        if (ierr == 0) {
            if (st) {
                array_t<T> tmp(st);
                if (fbPinned) st->endUse(); // the array has its own reference
                fbPinned = false;
                arr.swap(tmp);
            }
            else {
                arr.clear();
            }
        }
        else if (fbPinned && st != 0) {
            st->endUse();
            fbPinned = false;
        }

        LOGGER(ibis::gVerbose > 12)
            << "fileManager::getFile -- got " << arr.size()
            << " ints from " << name;
    }
    catch (...) {
        ierr = -1;
    }
    return ierr;
} // ibis::fileManager::getFile

/// Given a file name, place the content in an array_t<T>.  This function
/// will fail if there isn't enough memory to read the content of the file
/// immediately.
///
/// The return value is zero (0) if the function is successful, otherwise
/// returns a non-zero value.
template <typename T>
int ibis::fileManager::tryGetFile(const char* name, array_t<T>& arr,
                                  ACCESS_PREFERENCE pref) {
    int ierr;
    try {
        storage *st = 0;
        fbPinRequest = 1;
        fbPinned = false;
        ierr = tryGetFile(name, &st, pref);
        fbPinRequest = 0;
        if (ierr == 0) {
            if (st) {
                array_t<T> tmp(st);
                if (fbPinned) st->endUse(); // the array has its own reference
                fbPinned = false;
                arr.swap(tmp);
            }
            else {
                arr.clear();
            }
        }
        else if (fbPinned && st != 0) {
            st->endUse();
            fbPinned = false;
        }

        LOGGER(ibis::gVerbose > 12)
            << "fileManager::getFile -- got " << arr.size()
            << " ints from " << name;
    }
    catch (...) {
        ierr = 0;
    }
    return ierr;
} // ibis::fileManager::tryGetFile

void ibis::fileManager::makeRoom(uint64_t nbytes) {
    if (maxBytes == 0 || nbytes + totalBytes() <= maxBytes) return;
    ibis::util::mutexLock lck(&mutex, "fileManager::makeRoom");
    (void) unload(nbytes);
}

namespace {
thread_local bool fbExceedLimit = false;
// when a search for unused files found none, the next one is made after this
// time (in ms): every allocation would look at all the files otherwise
std::atomic<int64_t> fbNextEviction(0);
int64_t fbNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>
        (std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

bool ibis::fileManager::getExceedLimit() {return fbExceedLimit;}
void ibis::fileManager::setExceedLimit(bool on) {fbExceedLimit = on;}

bool ibis::fileManager::mayExceedLimit() {
    if (fbExceedLimit) return true;
    const std::shared_ptr<ibis::util::ThreadBudget> b =
        ibis::util::ThreadBudget::current();
    return b && b->exceedsCache();
}

bool ibis::fileManager::haveRoom(size_t n) {
    if (n + totalBytes() <= maxBytes) return true;
    const bool exceed = mayExceedLimit();
    if (! exceed || fbNowMs() >= fbNextEviction.load()) {
        instance().evictIdle(n);
        if (n + totalBytes() <= maxBytes) return true;
    }
    return exceed;
}

/// Remove files that nobody uses until there is room for sz bytes, and some
/// more, so that the next allocations do not have to look for files again.
/// It never waits for memory.  Nothing is done if the calling thread has the
/// mutex already: it is reading a file and called unload for it.
void ibis::fileManager::evictIdle(size_t sz) {
    if (pthread_mutex_lock(&mutex) != 0) return; // EDEADLK
    struct unlocker {
        pthread_mutex_t* m;
        ~unlocker() {(void) pthread_mutex_unlock(m);}
    } guard = {&mutex};
    if (sz + totalBytes() <= maxBytes) return; // another thread made room

    try {
        typedef std::pair<float, fileList::iterator> candidate;
        std::vector<candidate> idle;
        for (fileList::iterator it = mapped.begin(); it != mapped.end(); ++ it)
            if ((*it).second->inUse() == 0 && (*it).second->pastUse() > 0)
                idle.push_back(candidate((*it).second->score(), it));
        for (fileList::iterator it = incore.begin(); it != incore.end(); ++ it)
            if ((*it).second->inUse() == 0 && (*it).second->pastUse() > 0)
                idle.push_back(candidate((*it).second->score(), it));
        std::sort(idle.begin(), idle.end(),
                  [](const candidate& a, const candidate& b) {
                      return a.first < b.first;
                  });
        const uint64_t want = sz + maxBytes / 16;
        for (size_t i = 0;
             i < idle.size() && want + totalBytes() > maxBytes; ++ i) {
            fileList::iterator it = idle[i].second;
            roFile* tmp = (*it).second;
            if (tmp->mapped) mapped.erase(it);
            else incore.erase(it);
            delete tmp;
        }
    }
    catch (const std::bad_alloc&) {
        // the caller finds out that there is no room
    }
    if (sz + totalBytes() > maxBytes)
        fbNextEviction.store(fbNowMs() + 20);
}

int ibis::fileManager::getFilePinned(const char* name, storage** st,
                                     ACCESS_PREFERENCE pref) {
    fbPinRequest = 1;
    fbPinned = false;
    int ierr = getFile(name, st, pref);
    fbPinRequest = 0;
    if (ierr != 0 && fbPinned && st != 0 && *st != 0)
        (*st)->endUse();
    if (ierr != 0 && st != 0)
        *st = 0;
    fbPinned = false;
    return ierr;
}

int ibis::fileManager::tryGetFilePinned(const char* name, storage** st,
                                        ACCESS_PREFERENCE pref) {
    fbPinRequest = 1;
    fbPinned = false;
    int ierr = tryGetFile(name, st, pref);
    fbPinRequest = 0;
    if (ierr != 0 && fbPinned && st != 0 && *st != 0)
        (*st)->endUse();
    if (ierr != 0 && st != 0)
        *st = 0;
    fbPinned = false;
    return ierr;
}

// print the current status of the file manager
void ibis::fileManager::printStatus(std::ostream& out) const {
    size_t mtot=0, itot=0;
    char tstr[28];
    ibis::util::getLocalTime(tstr);

    //readLock lck("printStatus"); // acquiring lock here may cause dead lock
    out << "\n--- " << tstr << "\nThe number of memory mapped files is "
        << mapped.size() << ". (max = " << maxOpenFiles
        << ")\n";
    for (fileList::const_iterator it0 = mapped.begin();
         it0 != mapped.end(); ++it0) {
        mtot += (*it0).second->size();
        (*it0).second->printStatus(out);
    }
    out << "Size of all mapped files is " << ibis::util::groupby1000(mtot)
        << "\n\nThe number of files read into memory is " << incore.size()
        << "\n";
    for (fileList::const_iterator it1 = incore.begin();
         it1 != incore.end(); ++it1) {
        itot += (*it1).second->size();
        (*it1).second->printStatus(out);
    }
    out << "\nThe total size of all files read into memory is "
        << ibis::util::groupby1000(itot)
        << "\nSize of all named storages is "
        << ibis::util::groupby1000(itot + mtot)
        << "\nSize of all unnamed storages is "
        << ibis::util::groupby1000(ibis::fileManager::totalBytes()
                                   - (itot + mtot))
        << "\nThe total size of all named and unnamed storages is "
        << ibis::util::groupby1000(ibis::fileManager::totalBytes())
        << "\nThe prescribed maximum size is "
        << ibis::util::groupby1000(maxBytes)
        << "\nNumber of pages accessed (recorded so far) is "
        << page_count << " (page size = " << pagesize << ")\n"
        << std::endl;
} // ibis::fileManager::printStatus

// remove a file from cache
void ibis::fileManager::flushFile(const char* name) {
    if (name == 0 || *name == 0) return;
    ibis::util::mutexLock lck(&mutex, name);
    fileList::iterator it = mapped.find(name);
    if (it != mapped.end()) {
        if ((*it).second->inUse() == 0) {
            LOGGER(ibis::gVerbose > 7)
                << "fileManager::flushFile -- removing \"" << (*it).first
                << "\" from the list of mapped files";
            delete (*it).second;
            mapped.erase(it);
        }
        else {
            LOGGER(ibis::gVerbose > 2)
                << "fileManager::flushFile -- can not remove \"" << (*it).first
                << "\" because it is in use (" << (*it).second->inUse() << ')';
        }
    }
    else if (incore.end() != (it = incore.find(name))) {
        if ((*it).second->inUse() == 0) {
            LOGGER(ibis::gVerbose > 7)
                << "fileManager::flushFile -- removing \"" << (*it).first
                << "\" from the list of incore files";
            delete (*it).second;
            incore.erase(it);
        }
        else {
            LOGGER(ibis::gVerbose > 2)
                << "fileManager::flushFile -- can not remove \"" << (*it).first
                << "\" because it is in use (" << (*it).second->inUse() << ')';
        }
    }
    else {
        LOGGER(ibis::gVerbose > 7)
            << "fileManager::flushFile will do nothing because \"" << name
            << "\" is not tracked by the file manager";
    }
} // ibis::fileManager::flushFile

/// @note The incoming argument must be a whole directory name (either
/// absolute path or relative path, but the same path must have been used
/// to construct the data partition to start with), without leading or
/// trailing blanks in the name.
///
/// @example If there is a directory named "a" and another named "a1", when
/// the argument to this function is "a", it should remove every file in
/// "a", but leave those in "a1" alone.
void ibis::fileManager::flushDir(const char* name) {
    if (name == 0 || *name == 0) return;
    ibis::util::mutexLock lck(&mutex, name);
    LOGGER(ibis::gVerbose > 1)
        << "fileManager::flushDir -- removing records of all files in " << name;

    uint32_t deleted = 0;
    // Variable len1 holds the number of characters in name, variable len0
    // holds the number of characters before the terminating directory
    // separator (defined by FASTBIT_DIRSEP).  The logic of file name
    // comparison is as follows: a file is in the given directory if and
    // only if the first len1 characters match exactly of that of name, and
    // character number len1 must be the directorty separator (defined by
    // FASTBIT_DIRSEP).
    const uint32_t len1 = std::strlen(name);
    const uint32_t len0 = len1 - (FASTBIT_DIRSEP == name[len1-1]);

    // The lists are in the order of the names (strcmp), so the files of the
    // directory are next to each other.  Looking at all files instead, with
    // the lock of the file manager held, takes a time that is quadratic in
    // the number of partitions when a query flushes one after the other.
    const std::string prefix = std::string(name, len0) + FASTBIT_DIRSEP;
    uint32_t cnt = 0;
    fileList::iterator it = mapped.lower_bound(prefix.c_str());
    // look through the files of the directory in mapped
    while (it != mapped.end()) {
        fileList::iterator next = it; ++next;
        if (strncmp((*it).first, prefix.c_str(), prefix.size()) != 0) break;
        if ((*it).second->inUse() > 0) {
            ++ cnt;
            ibis::util::logger lg;
            lg() << "Warning -- fileManager::flushDir "
                 << "can not remove mapped file ("
                 << (*it).first << ").  It is in use";
            if (ibis::gVerbose > 3) {
                lg() << "\n";
                (*it).second->printStatus(lg());
            }
        }
        else {
            LOGGER(ibis::gVerbose > 7)
                << "fileManager::flushDir -- removing \""
                << (*it).first
                << "\" from the list of mapped files";
            delete (*it).second;
            mapped.erase(it);
            ++ deleted;
        }
        it = next;
    }

    it = incore.lower_bound(prefix.c_str());
    // loop through the files of the directory in incore
    while (it != incore.end()) {
        fileList::iterator next = it; ++next;
        if (strncmp((*it).first, prefix.c_str(), prefix.size()) != 0) break;
        if ((*it).second->inUse()) {
            ++ cnt;
            ibis::util::logger lg;
            lg() << "Warning -- fileManager::flushDir "
                 << "can not remove in-memory file ("
                 << (*it).first << ").  It is in use";
            if (ibis::gVerbose > 3) {
                lg() << "\n";
                (*it).second->printStatus(lg());
            }
        }
        else {
            LOGGER(ibis::gVerbose > 7)
                << "fileManager::flushDir -- removing \""
                << (*it).first
                << "\" from the list of incore files";
            delete (*it).second;
            incore.erase(it);
            ++ deleted;
        }
        it = next;
    }

    if (cnt) {// there are files in use
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- fileManager::flushDir(" << name
            << ") finished with " << cnt << " file"
            << (cnt>1?"s":"") << " still in memory";
    }
    else {
        LOGGER(ibis::gVerbose > 3)
            << "fileManager::flushDir -- removed " << deleted
            << " file" << (deleted>1?"s":"") << " from " << name;
    }
} // ibis::fileManager::flushDir

/// Change the class variable maxBytes to the newsize in bytes.  Return 0
/// if successful, a negative number otherwise.
///
/// This function simply changes the maximum bytes allowed, without
/// enforcing this limit.  Future operations that require more memory will
/// be subjected to the new cache size limit.
///
/// Reducing the cache size while there are on-going operations can have
/// very undesirable effects, therefore this function will not accept a new
/// size if it is less than the current number of bytes in memory.  It
/// might be helpful to call ibis::fileManager::clear to reduce the memory
/// usage before changing the cache size.
int ibis::fileManager::adjustCacheSize(uint64_t newsize) {
    ibis::util::mutexLock lock(&(ibis::util::envLock),
                               "fileManager::adjustCacheSize");
    if (newsize > ibis::fileManager::totalBytes()) {
        LOGGER(ibis::gVerbose > 0)
            << "fileManager::adjustCacheSize(" << newsize
            << ") changes cache size from " << maxBytes << " to " << newsize;
        maxBytes = newsize;
        return 0;
    }
    else {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::adjustCacheSize(" << newsize
            << ") can not proceed because the new size is not larger than "
            "the current memory used (" << ibis::fileManager::totalBytes()
            << ")";
        return -1;
    }
} // ibis::fileManager::adjustCacheSize

// Return the count of files that are memory mapped
unsigned int ibis::fileManager::getMaxOpenMmapFiles() const {
    return mapped.size();
} // ibis::fileManager::getMaxOpenMmapFiles

// Return the size in bytes of files that are memory mapped.
uint64_t ibis::fileManager::getMaxMmapBytes() const {
    uint64_t mtot=0;
    for (fileList::const_iterator it0 = mapped.begin(); it0 != mapped.end();
         ++it0) {
        mtot += (*it0).second->size();
    }
    return mtot;
} // ibis::fileManager::getMaxMmapBytes


/// This function cleans the memory cache used by FastBit.  It clears the
/// two lists of files held by this class and therefore makes the files not
/// accessible to any new objects.  <em>Important note, the actual
/// underlying memory may still be present if they are being actively
/// used.</em> This function is effective only if all other operations have
/// ceased!
/// 
/// To force an individual file to be unloaded use
/// ibis::fileManager::flushFile.  To force all files in a directory to be
/// unloaded used ibis::fileManager::flushDir.
///
/// @note This function will not do anything if it is not able to acquire a
/// write lock in the file manager object.
void ibis::fileManager::clear() {
    if (ibis::fileManager::totalBytes() == 0) {
        LOGGER(ibis::gVerbose > 6)
            << "fileManager::clear has nothing to do";
        return;
    }
    if (ibis::gVerbose > 6 ||
        (ibis::fileManager::totalBytes() > 0 && ibis::gVerbose > 2)) {
        ibis::util::logger lg;
        lg() << "fileManager::clear -- starting ...";
        printStatus(lg());
    }

    ibis::util::mutexLock mlck(&mutex, "fileManager::clear");
    invokeCleaners();
    unload(0);
    if (! mapped.empty() || ! incore.empty()) {
        std::vector<roFile*> tmp; // temporarily holds the read-only files
        // softWriteLock wlck("fileManager::clear");
        // if (! wlck.isLocked()) {
        //     if (ibis::gVerbose > 1) {
        //      ibis::util::logger lg;
        //      lg() << "Warning -- fileManager::clear failed to "
        //          "acquire a write lock for deleting the in-memory objects\n";
        //      if (ibis::gVerbose > 5) {
        //          printStatus(lg());
        //      }
        //      else {
        //          lg() << "There are " << mapped.size()
        //               << " memory map" << (mapped.size()>1?"s":"")
        //               << " and " << incore.empty()
        //               << " in-memory file"
        //               << (incore.size()>1?"s":"");
        //      }
        //     }
        //     return;
        // }

        tmp.reserve(mapped.size()+incore.size());
        for (fileList::const_iterator it=mapped.begin();
             it != mapped.end(); ++it) {
            tmp.push_back((*it).second);
        }
        mapped.clear();
        for (fileList::const_iterator it=incore.begin();
             it != incore.end(); ++it) {
            tmp.push_back((*it).second);
        }
        incore.clear();
        // delete the read-only files stored in the std::vector because the
        // FileList uses the name of the file (part of the object to be
        // deleted) as the key (of a std::map).  The delete function will
        // actually invoke the function ibis::fileManager::storage::clear
        // to free the memory
        for (size_t j = 0; j < tmp.size(); ++ j)
            delete tmp[j];
    }
    LOGGER((ibis::fileManager::totalBytes() != 0 && ibis::gVerbose > 0) ||
           ibis::gVerbose > 3)
        << "fileManager::clear -- completed with "
        << ibis::util::groupby1000(ibis::fileManager::totalBytes())
        << " byte" << (ibis::fileManager::totalBytes()>1 ? "s" : "")
        << " of storage remain in memory after removing all managed objects";
} // ibis::fileManager::clear

/// Register an external cleaner functor.  It will be invoked when the file
/// manager runs out of space.
void ibis::fileManager::addCleaner(const ibis::fileManager::cleaner* cl) {
    ibis::util::mutexLock lck(&mutex, "fileManager::addCleaner");
    cleanerList::const_iterator it = cleaners.find(cl);
    if (it == cleaners.end())
        cleaners.insert(cl);
} // ibis::fileManager::addCleaner

/// Unregister the cleaner functor.  Typically, this is only invoked when
/// the object is being freed.  For example, in the destructor of
/// ibis::part, the cleaner associated with the partition is unregistered.
void ibis::fileManager::removeCleaner(const ibis::fileManager::cleaner* cl) {
    ibis::util::mutexLock lck(&mutex, "fileManager::removeCleaner");
    cleanerList::iterator it = cleaners.find(cl);
    if (it != cleaners.end())
        cleaners.erase(it);
} // ibis::fileManager::removeCleaner

/// The instance function of the fileManager singleton.
ibis::fileManager& ibis::fileManager::instance() {
    static ibis::fileManager theManager;
    return theManager;
} // ibis::fileManager::instance

/// The protected constructor of the ibis::fileManager class.  There are
/// three parameters that can be specified in a configuration file to
/// control this object, fileManager.maxBytes, fileManager.maxOpenFiles,
/// and fileManager.minMapSize.  If you are unsure of what to do, then
/// don't specify anything -- the default values are typically acceptable.
///
/// \arg filemanager.maxBytes The maximum number of bytes of all objects
/// under control of the file manager, e.g.,
/// \verbatim
/// fileManager.maxBytes = 500MB
/// \endverbatim
/// One may specify a number followed by KB, MB, or GB (without space in
/// between).  If not specified, this constructor attempts to determine the
/// size of the physical memory available and will use half of the memory
/// for caching FastBit objects.
///
/// \arg fileManager.maxOpenFiles This file manager will keep the number of
/// open files below this specified maximum.  Note that FastBit usually
/// invokes the lower level function open, which typical can use more file
/// handles than the higher level ones such as fopen.  If not specified, it
/// will use three quarters of maximum file halder defined by _SC_OPEN_MAX.
///
/// \arg fileManager.minMapSize The minimal size of a file before FastBit
/// will attempt to use memory map on it.  For smaller files, it is more
/// efficient to read the whole content into memory rather than keeping a
/// file open.  The default value is defined by the macro FASTBIT_MIN_MAP_SIZE.
ibis::fileManager::fileManager()
    : page_count(0), minMapSize(FASTBIT_MIN_MAP_SIZE), nwaiting(0) {
    {
        size_t sz = static_cast<size_t>
            (ibis::gParameters().getNumber("fileManager.maxBytes"));
        if (sz > 0)
            maxBytes = sz;
        sz = static_cast<size_t>
            (ibis::gParameters().getNumber("fileManager.maxOpenFiles"));
        if (sz > 10)
            maxOpenFiles = sz;
        sz = static_cast<size_t>
            (ibis::gParameters().getNumber("fileManager.minMapSize"));
        if (sz != 0)
            minMapSize = sz;
    }
    if (maxBytes < FASTBIT_MIN_MAP_SIZE) {
        LOGGER(ibis::gVerbose > 3 && maxBytes > 0)
            << "user input parameter fileManager.maxBytes (" << maxBytes
            << ") is too small, trying to determine the physical memory "
            "size and use half of it";
#ifdef _SC_PHYS_PAGES
        // most *nix flavors defines this for physical number of pages
        uint64_t mem = 0;
#ifdef _SC_PAGESIZE
        pagesize = sysconf(_SC_PAGESIZE);
        mem = static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) * pagesize;
#elif defined(_SC_PAGE_SIZE)
        pagesize = sysconf(_SC_PAGE_SIZE);
        mem = static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) * pagesize;
#endif
        LOGGER(ibis::gVerbose > 4 && mem > 0)
            << "fileManager::ctor found the physical memory size to be "
            << mem << " bytes";
        mem /= 2; // allow half to be used by fileManager
        if (mem > 0)
            maxBytes = mem;
#elif defined(CTL_HW) && (defined(HW_MEMSIZE) || defined(HW_PHYSMEM))
        // BSD flavored systems provides sysctl for finding out the
        // physical memory size
        uint64_t mem = 0;
        size_t len = sizeof(mem);
        int mib[2] = {CTL_HW, 0};
#ifdef HW_MEMSIZE
        mib[1] = HW_MEMSIZE;
#else
        mib[1] = HW_PHYSMEM;
#endif
        if (sysctl(mib, 2, &mem, &len, NULL, 0) == 0 && len <= sizeof(mem)) {
            LOGGER(ibis::gVerbose > 4 && mem > 0)
                << "fileManager::ctor found the physical memory size to be "
                << mem << " bytes";
            mem >>= 1;
            if (mem > 0)
                maxBytes = mem;
        }
        else {
            LOGGER(ibis::gVerbose > 1)
                << "fileManager failed to determine the physical memory size "
                << "with sysctl(CTL_HW=" << CTL_HW << ", HW_PHYSMEM="
                << HW_PHYSMEM << ") -- "
                << (errno != 0 ? strerror(errno) :
                    (len != sizeof(mem)) ? "return value of incorrect size" :
                    "unknwon error")
                << ", mem=" << mem;
            maxBytes = _FASTBIT_DEFAULT_MEMORY_SIZE;
        }
#elif defined(_PSAPI_H_)
        // MS Windows uses psapi to physical memory size
        PERFORMANCE_INFORMATION pi;
        if (GetPerformanceInfo(&pi, sizeof(pi))) {
            size_t avail = pi.PhysicalAvailable;
            size_t mem = (pi.PhysicalTotal >> 1);
            LOGGER(ibis::gVerbose > 4 && mem > 0)
                << "fileManager::ctor found the physical memory size to be "
                << pi.PhysicalTotal * pi.PageSize << " bytes";
            if (avail > mem) mem = avail; // take it if available
            if (mem > 0)
                maxBytes = mem * pi.PageSize;
        }
        else {
            char *lpMsgBuf;
            FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | 
                          FORMAT_MESSAGE_FROM_SYSTEM | 
                          FORMAT_MESSAGE_IGNORE_INSERTS,
                          NULL, GetLastError(),
                          MAKELANGID(LANG_NEUTRAL,
                                     SUBLANG_DEFAULT),
                          (LPTSTR) &lpMsgBuf, 0, NULL);
            LOGGER(ibis::gVerbose >= 0)
                << "fileManager::ctor -- failed to determine the physical "
                << "memory size -- " << lpMsgBuf;
            LocalFree(lpMsgBuf);        // Free the buffer.
        }
        pagesize = pi.PageSize;
        //      SYSTEM_INFO sysinfo;
        //      GetSystemInfo(&sysinfo);
        //      pagesize = sysinfo.dwPageSize;
#else
        maxBytes = _FASTBIT_DEFAULT_MEMORY_SIZE;
        LOGGER(ibis::gVerbose > 2)
            << "fileManager::ctor -- using a default value of " << maxBytes
            << " bytes";
#endif
    }
#if defined(RLIMIT_DATA) && defined(unix) && !defined(_WIN32)
    // limit on data size defined, check its value
    struct rlimit rlim;
    if (getrlimit(RLIMIT_DATA, &rlim) == 0) {
        LOGGER(ibis::gVerbose > 3)
            << "  current data limit: " << rlim.rlim_cur << " (soft), "
            << rlim.rlim_max << " (hard)";
        if (maxBytes >= rlim.rlim_max)
            maxBytes = (rlim.rlim_cur > _FASTBIT_DEFAULT_MEMORY_SIZE ?
                        rlim.rlim_cur : _FASTBIT_DEFAULT_MEMORY_SIZE);
    }
#endif
    if (maxOpenFiles < 8) { // maxOpenFiles is too small
#if defined(_SC_OPEN_MAX)
        // maximum number of open files is defined in sysconf
        uint32_t sz = sysconf(_SC_OPEN_MAX);
        maxOpenFiles = static_cast<uint32_t>(0.75*sz);
#elif defined(OPEN_MAX)
        maxOpenFiles = static_cast<int>(0.8*OPEN_MAX);
#elif defined(STREAM_MAX)
        maxOpenFiles = static_cast<int>(0.9*STREAM_MAX);
#else
        maxOpenFiles = 60;
#endif
    }
#if defined(FOPEN_MAX)
    // should be able to open more files than FOPEN_MAX
    if (maxOpenFiles < FOPEN_MAX)
        maxOpenFiles = FOPEN_MAX;
#endif
    // if (pthread_rwlock_init(&lock, 0) != 0)
    //  throw ibis::bad_alloc("pthread_rwlock_init failed in fileManager "
    //                        "ctor");
    // an error checking mutex: evictIdle can be called by a thread that has it
    pthread_mutexattr_t mattr;
    (void) pthread_mutexattr_init(&mattr);
    (void) pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_ERRORCHECK);
    const int merr = pthread_mutex_init(&mutex, &mattr);
    (void) pthread_mutexattr_destroy(&mattr);
    if (merr != 0)
        throw ibis::bad_alloc("pthread_mutex_init failed in "
                              "fileManager ctor" IBIS_FILE_LINE);
    if (pthread_cond_init(&cond, 0) != 0)
        throw ibis::bad_alloc("pthread_cond_init(cond) failed in "
                              "fileManager ctor" IBIS_FILE_LINE);
    if (pthread_cond_init(&readCond, 0) != 0)
        throw ibis::bad_alloc("pthread_cond_init(readCond) failed in "
                              "fileManager ctor" IBIS_FILE_LINE);

    LOGGER(ibis::gVerbose > 1)
        << "fileManager initialization complete -- maxBytes="
        << maxBytes << ", maxOpenFiles=" << maxOpenFiles;
} // ibis::fileManager::fileManager

/// Destructor.
ibis::fileManager::~fileManager() {
    ibis::util::clear(ibis::datasets);
    clear();
    // (void)pthread_rwlock_destroy(&lock);
    (void)pthread_mutex_destroy(&mutex);
    (void)pthread_cond_destroy(&cond);
    LOGGER(ibis::gVerbose > 1)
        << "fileManager decommissioned\n";
} // ibis::fileManager::~fileManager

/// Record a newly allocated storage in the two lists.
/// The caller needs to hold a mutex lock on the file manager to ensure
/// correct operations.
void ibis::fileManager::recordFile(ibis::fileManager::roFile *st) {
    if (st == 0 || st->filename() == 0) return;
    if (st->begin() == st->end()) return;
    std::string evt = "fileManager::recordFile";
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(st) << ", "
            << static_cast<void*>(st->begin()) << ", " << st->size()
            << ", " << st->filename() << ")";
        evt += oss.str();
    }

    LOGGER(ibis::gVerbose > 12)
        << evt << " -- record storage object " << (void*)st;
    if (st->mapped) {
        fileList::const_iterator it = mapped.find(st->filename());
        if (it == mapped.end()) {
            if (incore.find(st->filename()) != incore.end()) {
                LOGGER(ibis::gVerbose >= 0)
                    << "Warning -- " << evt
                    << " trying to register a memory mapped storage object ("
                    << st->filename()
                    << ") while one with the same name is already in "
                    << "the incore list" IBIS_FILE_LINE;
                throw "fileManager::recordFile trying to register two "
                    "storages with the same file name (old incore, "
                    "new mapped)" IBIS_FILE_LINE;
            }
            mapped[st->filename()] = st;
        }
        else if (st != (*it).second) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- " << evt
                << " trying to register a memory mapped storage object ("
                << st->filename()
                << ") while one with the same name is already in "
                << "the mapped list" IBIS_FILE_LINE;
            throw "fileManager::recordFile trying to register two "
                "storage related the same file (both mapped)" IBIS_FILE_LINE;
        }
    }
    else {
        fileList::const_iterator it = incore.find(st->filename());
        if (it == incore.end()) {
            if (mapped.find(st->filename()) != mapped.end()) {
                LOGGER(ibis::gVerbose >= 0)
                    << "Warning -- " << evt
                    << " trying to register an incore storage object ("
                    << st->filename()
                    << ") while one with the same name is already in "
                    << "the mapped list" IBIS_FILE_LINE;
                throw "fileManager::recordFile trying to register two "
                    "storage related the same file (old mapped, "
                    "new incore)" IBIS_FILE_LINE;
            }
            incore[st->filename()] = st;
        }
        else if (st != (*it).second) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- " << evt
                << " trying to register an incore storage object ("
                << st->filename()
                << ") while one with the same name is already in "
                << "the mapped list" IBIS_FILE_LINE;
            throw "fileManager::recordFile trying to register two "
                "storage related the same file (both incore)" IBIS_FILE_LINE;
        }
    }
} // ibis::fileManager::recordFile

/// Remove the file name from the list of files tracked.
/// This operation can only be performed on a file whose content has been
/// read into memory, not on a file being mapped.
///
/// @note The caller is expected to hold a mutex lock on the file manager.
void ibis::fileManager::unrecordFile(ibis::fileManager::roFile *st) {
    if (st == 0 || st->filename() == 0) return;
    std::string evt = "fileManager::unrecordFile";
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(st) << ", "
            << static_cast<void*>(st->begin()) << ", " << st->size()
            << ", " << st->filename() << ")";
        evt += oss.str();
    }

    fileList::iterator it = incore.find(st->filename());
    if (it == incore.end()) {
        LOGGER(ibis::gVerbose > 6)
            << evt << " -- the given filename is not on the list incore";
    }
    else if (st != (*it).second) {
        incore.erase(it);
        LOGGER(ibis::gVerbose > 12)
            << evt << " removed " << st->filename() << " from incore";
    }
} // ibis::fileManager::unrecordFile

/// The name of a file is on the list of the files being read.  Whatever way
/// the reading ends, it is taken from the list and the threads that wait for
/// the file are told; they waited forever when it ended with an error.
struct ibis::fileManager::readGuard {
    ibis::fileManager &fm;
    const char *name;
    roFile *file;
    readGuard(ibis::fileManager &f, const char *n) : fm(f), name(n), file(0) {}
    ~readGuard() {
        fm.reading.erase(name);
        (void) pthread_cond_broadcast(&fm.readCond);
        delete file;
    }
};

/// Retrieve the file content as a storage object.  The object *st returned
/// from this function is owned by the fileManager.  The caller should NOT
/// delete *st!  This function will wait for the fileManager to unload some
/// in-memory objects if there isn't enough memory for the file.
///
/// Upon successful completion of the task, it returns zero; otherwise, it
/// returns a non-zero value to indicate an error and it does not modify the
/// content of storage object.
void ibis::fileManager::readNoLock(roFile *file, const char *name) {
    struct relock {
        pthread_mutex_t *m;
        ~relock() {pthread_mutex_lock(m);}
    };
    pthread_mutex_unlock(&mutex);
    relock guard = {&mutex};
    file->doRead(name);
} // ibis::fileManager::readNoLock

int ibis::fileManager::getFile(const char* name, storage **st,
                               ACCESS_PREFERENCE pref) {
    if (name == 0 || *name == 0 || st == 0) return -100;
    int ierr = 0;
    uint64_t bytes = 0; // the file size in bytes
    bool compressed = false; // is it a zstd compressed data file
    std::string evt = "fileManager::getFile";
    if (ibis::gVerbose > 2) {
        evt += '(';
        evt += name;
        evt += ')';
    }
    {   // determine the file size, whether the file exists or not
        Stat_T tmp;
        if (0 == UnixStat(name, &tmp)) {
            bytes = tmp.st_size;
            if (bytes >= ibis::zfile::HEADER_SIZE &&
                ibis::zfile::isCompressed(name)) {
                // the in-memory size is the decompressed size
                compressed = true;
                const int64_t lsz = ibis::zfile::logicalSize(name);
                bytes = (lsz > 0 ? lsz : 0);
            }
            if (bytes == 0) {
                LOGGER(ibis::gVerbose >= 0)
                    << evt << ": the named file is empty";
                return -106;
            }
        }
        else {
            if (ibis::gVerbose > 11 || errno != ENOENT) {
                LOGGER(ibis::gVerbose >= 0)
                    << "fileManager::getFile(" << name
                    << ") -- command stat failed: " << strerror(errno);
            }
            return -101;
        }
    }

    //20100922readLock rock(evt.c_str());
    ibis::util::mutexLock lck(&mutex, evt.c_str()); // only one instance can run
    // Is the named file in memory?  If another thread is reading it, wait and
    // look again.  The file is not there afterward if that thread failed, or if
    // the file was removed again before this thread ran: this one reads it.
    fileList::iterator it;
    for (;;) {
        it = mapped.find(name);
        if (it != mapped.end()) {
            *st = (*it).second; pinForCaller(*st);
            return ierr;
        }
        it = incore.find(name);
        if (it != incore.end()) {
            *st = (*it).second; pinForCaller(*st);
            return ierr;
        }
        if (reading.find(name) == reading.end()) break;
        LOGGER(ibis::gVerbose > 5)
            << evt << " -- waiting for another thread to read \""
            << name << "\"";
        if (0 != pthread_cond_wait(&readCond, &mutex))
            return -112;
    }
    readGuard rguard(*this, name);
    reading.insert(name); // add to the reading list
    LOGGER(ibis::gVerbose > 5)
        << evt << " -- attempting to read " << name << " ("
        << bytes << " bytes)";

    //////////////////////////////////////////////////////////////////////
    // need to actually open it up -- need to modify the two lists
    // unload enough files to free up space
    if (bytes + ibis::fileManager::totalBytes() > maxBytes) {
        LOGGER(ibis::gVerbose > 5)
            << evt << " -- need to unload " << bytes
            << " bytes for \"" << name << "\", maxBytes="
            << ibis::util::groupby1000(maxBytes) << ", totalBytes="
            << ibis::util::groupby1000(ibis::fileManager::totalBytes());
        ierr = unload(bytes);
    }
    else if (mapped.size() >= maxOpenFiles && bytes >= minMapSize) {
        LOGGER(ibis::gVerbose > 7)
            << evt << " -- need to unload some files before reading \""
            << name << "\", maxBytes=" << ibis::util::groupby1000(maxBytes)
            << ", totalBytes="
            << ibis::util::groupby1000(ibis::fileManager::totalBytes());
        ierr = unload(0); // unload whatever can be freed
    }
    if (ierr < 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- " << evt << " failed to free up "
            << ibis::util::groupby1000(bytes) << " bytes to read \""
            << name << "\", ierr = -102";
        return -102;
    }

    ibis::fileManager::roFile* tmp = new ibis::fileManager::roFile();
    if (tmp == 0) {
        LOGGER(ibis::gVerbose >= 0)
            << evt << " -- failed to allocate a new roFile object for \""
            << name << "\"";
        return -103;
    }
    rguard.file = tmp; // deleted if the reading throws
    ibis::horometer timer;
    if (ibis::gVerbose > 7)
        timer.start();
#if defined(HAVE_FILE_MAP)
    // now we can ask the question: "to map or not to map?"
    size_t sz = minMapSize;
    if (mapped.size() > (maxOpenFiles >> 1)) {
        // compute the maximum size of the first ten files
        it = mapped.begin();
        for (int cnt = 0; cnt < 10 && it != mapped.end(); ++ cnt, ++ it)
            if (sz < (*it).second->size())
                sz = (*it).second->size();
        if (sz < FASTBIT_MIN_MAP_SIZE)
            sz = FASTBIT_MIN_MAP_SIZE;
    }
    if (!compressed && mapped.size() < maxOpenFiles &&
        (pref == PREFER_MMAP || (pref == MMAP_LARGE_FILES && bytes >= sz))) {
        // map the file read-only
        tmp->mapFile(name);
        if (tmp->begin() == 0) {
            try {
                tmp->enlarge(bytes);
            }
            catch (std::bad_alloc& e1) {
                // retry once
                LOGGER(ibis::gVerbose > 7)
                    << evt << " -- need to unload some files before reading \""
                    << name << "\", maxBytes=" << maxBytes
                    << ", totalBytes=" << ibis::fileManager::totalBytes();
                (void) unload(0); // unload whatever can be freed
                tmp->enlarge(bytes);
            }
            catch (...) {
                // simply rethrow
                throw;
            }
            // read the file into memory
            readNoLock(tmp, name);
        }
    }
    else {
        try {
            tmp->enlarge(bytes);
        }
        catch (std::bad_alloc& e1) {
            // retry once
            LOGGER(ibis::gVerbose > 7)
                << evt << " -- need to unload some files before reading \""
                << name << "\", maxBytes=" << maxBytes
                << ", totalBytes=" << ibis::fileManager::totalBytes();
            (void) unload(0); // unload whatever can be freed
            tmp->enlarge(bytes);
        }
        catch (...) {
            // simply rethrow
            throw;
        }
        // read the file into memory
        readNoLock(tmp, name);
    }
#else
    try {
        tmp->enlarge(bytes);
    }
    catch (std::bad_alloc& e1) {
        // retry once
        LOGGER(ibis::gVerbose > 7)
            << evt << " -- need to unload some files before reading \""
            << name << "\", maxBytes=" << maxBytes
            << ", totalBytes=" << ibis::fileManager::totalBytes();
        (void) unload(0); // unload whatever can be freed
        tmp->enlarge(bytes);
    }
    catch (...) {
        // simply rethrow
        throw;
    }
    readNoLock(tmp, name);
#endif
    rguard.file = 0;
    if (tmp->size() == bytes) {
        recordFile(tmp);
        LOGGER(ibis::gVerbose > 4)
            << evt << " -- completed "
            << (tmp->isFileMap()?"mmapping":"retrieving") << " "
            << tmp->size() << " bytes from " << name;

        if (ibis::gVerbose > 7) {
            timer.stop();
            double tcpu = timer.CPUTime();
            double treal = timer.realTime();
            double rt1 = tcpu > 0 ? (1e-6*tmp->size()/tcpu) : 0.0;
            double rt2 = treal > 0 ? (1e-6*tmp->size()/treal) : 0.0;
            ibis::util::logger lg;
            lg() << evt << " took " << treal << " sec(elapsed) ["
                 << tcpu << " sec(CPU)] to "
                 << (tmp->isFileMap()?"mmap ":"read ") << tmp->size()
                 << " bytes at a speed of " << rt2
                 << " MB/s [" << rt1 << "]";
            if (ibis::gVerbose > 11) {
                lg() << "\n";
                (void) tmp->printStatus(lg());
            }
        }

        *st = tmp; pinForCaller(*st); // pass tmp to the caller
        ierr = 0;
    }
    else {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " failed retrieving " << bytes
            << " bytes (actually retrieved " << tmp->size() << ")";
        delete tmp;
        ierr = -104;
    }

    reading.erase(name); // no longer on the list reading
    (void) pthread_cond_broadcast(&readCond); // tell all others
    return ierr;
} // int ibis::fileManager::getFile

/// Try to retrieve the content of the named file.  The storage object *st
/// returned from this function is owned by the fileManager.  The caller is
/// NOT to delete *st.  This function will not wait for the fileManager to
/// free any memory if there isn't enough free space available.
///
/// It returns 0 to indicate success and a negative value to indicate
/// error.  In particular, it returns -102 if there is not enough space to
/// read the whole file into memory.
int ibis::fileManager::tryGetFile(const char* name, storage **st,
                                  ACCESS_PREFERENCE pref) {
    if (name == 0 || *name == 0 || st == 0) return -100;
#if DEBUG+0 > 1 || _DEBUG+0 > 1
    LOGGER(ibis::gVerbose > 5)
        << "DEBUG -- fileManager::tryGetFile -- attempt to retrieve \"" << name
        << "\", currently there are " << mapped.size() << " mapped files and "
        << incore.size() << " incore files";
#endif
    int ierr = 0;
    uint64_t bytes = 0; // the file size in bytes
    bool compressed = false; // is it a zstd compressed data file
    std::string evt = "fileManager::tryGetFile";
    if (ibis::gVerbose > 0) {
        evt += '(';
        evt += name;
        evt += ')';
    }
    //20100922readLock rock("tryGetFile");
    ibis::util::mutexLock lck(&mutex, evt.c_str());

    // is the named file among those mapped ?
    fileList::iterator it = mapped.find(name);
    if (it != mapped.end()) { // found it
        *st = (*it).second; pinForCaller(*st);
        return ierr;
    }

    // is the named file among those incore
    it = incore.find(name);
    if (it != incore.end()) { // found it
        *st = (*it).second; pinForCaller(*st);
        return ierr;
    }

    {   // first determine the file size, whether the file exist or not
        Stat_T tmp;
        if (0 == UnixStat(name, &tmp)) {
            bytes = tmp.st_size;
            if (bytes >= ibis::zfile::HEADER_SIZE &&
                ibis::zfile::isCompressed(name)) {
                // the in-memory size is the decompressed size
                compressed = true;
                const int64_t lsz = ibis::zfile::logicalSize(name);
                bytes = (lsz > 0 ? lsz : 0);
            }
            if (bytes == 0) {
                LOGGER(ibis::gVerbose > 2)
                    << "Warning -- " << evt << " can not process an empty file";
                return -106;
            }
        }
        else {
            if (ibis::gVerbose > 11 || errno != ENOENT) {
                LOGGER(ibis::gVerbose > 2)
                    << "Warning -- " << evt
                    << " failed to find stat of the named file -- "
                    << strerror(errno);
            }
            return -101;
        }
    }

    // not enough space to get the file
    if (bytes + ibis::fileManager::totalBytes() > maxBytes) {
        return -102; // not enough space
    }
    if (reading.find(name) != reading.end()) {
        return -111; // another thread is reading the same file
    }
    readGuard rguard(*this, name);
    reading.insert(name); // record the name
    LOGGER(ibis::gVerbose > 5)
        << evt << " determined the file size to be " << bytes;

    //////////////////////////////////////////////////////////////////////
    // need to actually open it up -- need to modify the two lists
    ibis::fileManager::roFile* tmp = new ibis::fileManager::roFile();
    rguard.file = tmp; // deleted if the reading throws
    ibis::horometer timer;
    if (ibis::gVerbose > 7)
        timer.start();
    // "to map or not to map", that is the question
#if defined(HAVE_FILE_MAP)
    size_t sz = minMapSize;
    if (mapped.size() > (maxOpenFiles >> 1)) {
        fileList::const_iterator mit = mapped.begin();
        for (int cnt = 0; cnt < 10 && mit != mapped.end(); ++ cnt, ++ mit)
            if (sz < (*mit).second->size())
                sz = (*mit).second->size();
        if (sz < FASTBIT_MIN_MAP_SIZE)
            sz = FASTBIT_MIN_MAP_SIZE;
    }
    if (!compressed && mapped.size() < maxOpenFiles &&
        (pref == PREFER_MMAP || (pref == MMAP_LARGE_FILES && bytes >= sz))) {
        // map the file read-only
        tmp->mapFile(name);
        if (tmp->begin() == 0) {
            try {
                tmp->enlarge(bytes);
            }
            catch (std::bad_alloc& e1) {
                // retry once
                LOGGER(ibis::gVerbose > 7)
                    << evt << " -- need to unload some files before reading \""
                    << name << "\", maxBytes=" << maxBytes
                    << ", totalBytes=" << ibis::fileManager::totalBytes();
                (void) unload(0); // unload whatever can be freed
                tmp->enlarge(bytes);
            }
            catch (...) {
                // simply rethrow
                throw;
            }
            // read the file into memory
            readNoLock(tmp, name);
        }
    }
    else {
        try {
            tmp->enlarge(bytes);
        }
        catch (std::bad_alloc& e1) {
            // retry once
            LOGGER(ibis::gVerbose > 7)
                << evt << " -- need to unload some files before reading \""
                << name << "\", maxBytes=" << maxBytes
                << ", totalBytes=" << ibis::fileManager::totalBytes();
            (void) unload(0); // unload whatever can be freed
            tmp->enlarge(bytes);
        }
        catch (...) {
            // simply rethrow
            throw;
        }
        // read the file into memory
        readNoLock(tmp, name);
    }
#else
    try {
        tmp->enlarge(bytes);
    }
    catch (std::bad_alloc& e1) {
        // retry once
        LOGGER(ibis::gVerbose > 7)
            << evt << " -- need to unload some files before reading \""
            << name << "\", maxBytes=" << maxBytes
            << ", totalBytes=" << ibis::fileManager::totalBytes();
        (void) unload(0); // unload whatever can be freed
        tmp->enlarge(bytes);
    }
    catch (...) {
        // simply rethrow
        throw;
    }
    readNoLock(tmp, name);
#endif
    rguard.file = 0;
    if (tmp->size() == bytes) {
        recordFile(tmp);
        LOGGER(ibis::gVerbose > 4)
            << evt << " completed "
            << (tmp->isFileMap()?"mmapping":"retrieving") << " "
            << tmp->size() << " bytes";

        if (ibis::gVerbose > 7) {
            timer.stop();
            double tcpu = timer.CPUTime();
            double treal = timer.realTime();
            double rt1 = tcpu > 0 ? (1e-6*tmp->size()/tcpu) : 0.0;
            double rt2 = treal > 0 ? (1e-6*tmp->size()/treal) : 0.0;
            ibis::util::logger lg;
            lg() << evt << " took " << treal << " sec(elapsed) ["
                 << tcpu  << " sec(CPU)] to "
                 << (tmp->isFileMap()?"mmap ":"read ") << tmp->size()
                 << " bytes at a speed of " << rt2
                 << " MB/s [" << rt1 << "]";
            if (ibis::gVerbose > 11) {
                lg() << "\n";
                (void) tmp->printStatus(lg());
            }
        }

        *st = tmp; pinForCaller(*st); // pass tmp to the caller
        ierr = 0;
    }
    else {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " failed retrieving "
            << bytes << " bytes (actually retrieved " << tmp->size() << ")";
        delete tmp;
        ierr = -107;
    }

    reading.erase(name);    // no longer on the list reading
    (void) pthread_cond_broadcast(&readCond); // tell all others
    return ierr;
} // ibis::fileManager::tryGetFile

/// Retrieve a portion of a file content.  Both the file name and the file
/// descriptor are passed in to this function so that it can make a
/// decision on whether to use a file map or directly read the content into
/// memory.  It prefers the read option more because the caller is more
/// like to touch every bytes in an explicitly specified portion of a
/// file.  More specifically, it uses file map only if the file of the file
/// segement is 4 * FASTBIT_MIN_MAP_SIZE and the number of mapped files is
/// less than half of the maxOpenFiles.
ibis::fileManager::storage*
ibis::fileManager::getFileSegment(const char* name, const int fdes,
                                  const off_t b, const off_t e) {
#if DEBUG+0 > 1 || _DEBUG+0 > 1
    LOGGER(ibis::gVerbose > 5)
        << "DEBUG -- fileManager::getFileSegment -- attempt to retrieve \""
        << name << "\" from " << b << " to " << e;
#endif
    ibis::fileManager::storage *st = 0;
    if (((name == 0 || *name == 0) && fdes < 0) || b >= e)
        return st;

    int ierr = 0;
    uint64_t bytes = e - b; // the size (in bytes) of the file segment
    std::string evt = "fileManager::getFileSegment";
    if (ibis::gVerbose > 4) {
        std::ostringstream oss;
        oss << "(" << (name != 0 && *name != 0 ? name : "?") << ", "
            << fdes << ", " << b << ", " << e << ")";
        evt += oss.str();
    }
    LOGGER(ibis::gVerbose > 5) << evt << " ...";

    //////////////////////////////////////////////////////////////////////
    // need to actually open it up -- need to modify the two lists
    // unload enough files to free up space
    if (bytes + ibis::fileManager::totalBytes() > maxBytes) {
        LOGGER(ibis::gVerbose > 5)
            << evt << " -- need to unload " << bytes << " bytes for \""
            << name << "\", maxBytes=" << ibis::util::groupby1000(maxBytes)
            << ", totalBytes="
            << ibis::util::groupby1000(ibis::fileManager::totalBytes());
        ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                  evt.c_str());
        ierr = ibis::fileManager::instance().unload(bytes);
    }
    if (ierr < 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- " << evt << " failed to free up "
            << ibis::util::groupby1000(bytes) << "bytes to read \""
            << name << '"';
        ierr = -108;
        return st;
    }

    ibis::horometer timer;
    if (ibis::gVerbose > 7)
        timer.start();
    bool ismapped = false;
    // "to map or not to map", that is the question
#if defined(HAVE_FILE_MAP)
    if (name != 0 && *name != 0) {
        size_t sz = (FASTBIT_MIN_MAP_SIZE << 2); // more than 4 pages
        const size_t nmapped = ibis::fileManager::instance().mapped.size();
        if (nmapped+nmapped < maxOpenFiles && bytes >= sz &&
            !ibis::zfile::isCompressed(name)) {
            // map the file read-only
            try {
                st = new ibis::fileManager::rofSegment(name, b, e);
                ismapped = true;
            }
            catch (...) {
                if (fdes >= 0) {
                    st = new ibis::fileManager::storage(fdes, b, e);
                }
                else {
                    st = new ibis::fileManager::storage(name, b, e);
                }
                ismapped = false;
            }
        }
        else if (fdes >= 0) {
            st = new ibis::fileManager::storage(fdes, b, e);
        }
        else {
            st = new ibis::fileManager::storage(name, b, e);
        }
    }
    else if (fdes >= 0) {
        st = new ibis::fileManager::storage(fdes, b, e);
    }
#else
    if (fdes >= 0) {
        st = new ibis::fileManager::storage(fdes, b, e);
    }
    else {
        st = new ibis::fileManager::storage(name, b, e);
    }
#endif
    if (st->size() == bytes) {
        LOGGER(ibis::gVerbose > 4)
            << evt <<" completed " << (ismapped?"mmapping":"reading")
            << " " << st->size() << " bytes";

        if (ibis::gVerbose > 7) {
            timer.stop();
            double tcpu = timer.CPUTime();
            double treal = timer.realTime();
            double rt1 = tcpu > 0 ? (1e-6*st->size()/tcpu) : 0.0;
            double rt2 = treal > 0 ? (1e-6*st->size()/treal) : 0.0;
            ibis::util::logger lg;
            lg() << evt << " took " << treal <<  " sec(elapsed) ["
                 << tcpu << " sec(CPU)] to "
                 << (st->isFileMap()?"mmap ":"read ") << st->size()
                 << " bytes at a speed of " << rt2 << " MB/s ["
                 << rt1 << "]";
            if (ibis::gVerbose > 11) {
                lg() << "\n";
                (void) st->printStatus(lg());
            }
        }
    }
    else {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " failed retrieving " << bytes
            << " bytes (actually retrieved " << (st ? st->size() : 0U) << ")";
    }
    return st;
} // ibis::fileManager::getFileSegment

/// Unload enough space so that @c sz bytes can be read into memory.
/// Caller must hold a mutex lock to prevent simutaneous invocation of this
/// function.  It will wait a maximum of FASTBIT_MAX_WAIT_TIME seconds if
/// not enough memory can be freed immediately.
int ibis::fileManager::unload(size_t sz) {
    if (sz > 0 && maxBytes > ibis::fileManager::totalBytes() &&
        sz+ibis::fileManager::totalBytes() <= maxBytes) {
        // there is enough space
        return 0;
    }
    const bool exceed = mayExceedLimit();
    if (sz > maxBytes && exceed) {
        sz = 0; // unload what can be unloaded and use more than the limit
    }
    if (sz > maxBytes) {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- request fileManager::unload(" << sz
            << ") can not be honored, maxBytes (" << std::setprecision(3)
            << static_cast<double>(maxBytes) << ") too small";
        return -113;
    }
    if (ibis::gVerbose > 4) {
        ibis::util::logger lg;
        if (ibis::gVerbose > 8) {
            printStatus(lg());
            lg() << "\n";
        }
        if (sz > 0)
            lg() << "fileManager::unload -- to free up " << sz
                 << " bytes of space (totalBytes="
                 << ibis::util::groupby1000(ibis::fileManager::totalBytes())
                 << ", maxBytes=" << ibis::util::groupby1000(maxBytes) << ")";
        else
            lg() << "fileManager::unload -- to free up all unused "
                 << "space (totalBytes="
                 << ibis::util::groupby1000(ibis::fileManager::totalBytes())
                 << ", maxBytes=" << ibis::util::groupby1000(maxBytes) << ")";
    }

    // collect the list of files that can be unloaded
    std::vector<fileList::iterator> candidates;
    fileList::iterator it;
    time_t startTime = time(0);
    time_t current = startTime;

    do { // will wait
        {
            size_t sum = 0; // the total bytes that can can be unloaded
            for (it=mapped.begin(); it!=mapped.end(); ++it) {
                if ((*it).second->inUse() == 0 &&
                    (*it).second->pastUse() > 0) {
                    sum += (*it).second->size();
                }
            }
            for (it=incore.begin(); it!=incore.end(); ++it) {
                if ((*it).second->inUse() == 0 &&
                    (*it).second->pastUse() > 0) {
                    sum += (*it).second->size();
                }
            }
            const uint64_t tb = ibis::fileManager::totalBytes();
            if (sz == 0 || maxBytes <= tb || maxBytes+sum < tb+sz)
                // invoke the external cleaners
                invokeCleaners();
        }

        // collects the candidates to be removed
        for (it=mapped.begin(); it!=mapped.end(); ++it) {
            if ((*it).second->inUse() == 0 &&
                (*it).second->pastUse() > 0) {
                candidates.push_back(it);
            }
        }
        for (it=incore.begin(); it!=incore.end(); ++it) {
            if ((*it).second->inUse() == 0 &&
                (*it).second->pastUse() > 0) {
                candidates.push_back(it);
            }
        }

        if (candidates.size() > 1) {
            // sort the candidates in descending order of scores
            const size_t ncand = candidates.size();
            std::vector<float> scores(candidates.size());
            for (unsigned i = 0; i < ncand; ++ i) {
                scores[i] = (*(candidates[i])).second->score();
            }
            for (unsigned stride = ncand/2; stride > 0; stride /= 2) {
                for (unsigned i = 0; i < ncand - stride; ++ i) {
                    if (scores[i] < scores[i+stride]) {
                        float tmp = scores[i];
                        scores[i] = scores[i+stride];
                        scores[i+stride] = tmp;
                        it = candidates[i];
                        candidates[i] = candidates[i+stride];
                        candidates[i+stride] = it;
                    }
                }
            }
        }
        if (sz == 0) {
            LOGGER(ibis::gVerbose > 1 && candidates.size() > 0)
                << "fileManager::unload -- to unload all ("
                << candidates.size() << ") inactive files";
            for (size_t i = 0; i < candidates.size(); ++ i) {
                it = candidates[i];
                roFile *tmp = (*it).second; // fileManager::roFile to delete
                if (ibis::gVerbose > 3) {
                    ibis::util::logger lg;
                    lg() << "fileManager::unload " << (*it).first;
                    if (ibis::gVerbose > 7) {
                        lg() << "\n";
                        (*it).second->printStatus(lg());
                    }
                }
                if (tmp->mapped) {
                    mapped.erase(it);
                }
                else {
                    incore.erase(it);
                }
                delete tmp;
            }
            return 0;
        }
        else if (candidates.size() > 0) {
            // note: totalBytes is updated when an object is deleted
            while (candidates.size() > 0 &&
                   maxBytes-sz < ibis::fileManager::totalBytes())  {
                it = candidates.back();
                roFile *tmp = (*it).second;
                if (ibis::gVerbose > 3) {
                    ibis::util::logger lg;
                    lg() << "fileManager::unload " << (*it).first;
                    if (ibis::gVerbose > 7) {
                        lg() << "\n";
                        (*it).second->printStatus(lg());
                    }
                }

                if (tmp->mapped) {
                    mapped.erase(it);
                }
                else {
                    incore.erase(it);
                }
                delete tmp; // remove the target selected
                candidates.resize(candidates.size()-1);
            }
            if (maxBytes >= sz+ibis::fileManager::totalBytes())
                return 0;
        }

        candidates.clear(); // remove space taken up by candiates

        if (exceed) return 0; // use more than the limit, do not wait

        ++ nwaiting;
        if (ibis::gVerbose > 3) {
            ibis::util::logger lg;
            lg() << "fileManager::unload failed to find "
                 << ibis::util::groupby1000(sz)
                 << " bytes of free space (totalBytes="
                 << ibis::util::groupby1000(ibis::fileManager::totalBytes())
                 << ", maxBytes=" << ibis::util::groupby1000(maxBytes)
                 << "), will wait...";
            if (ibis::gVerbose > 5) {
                lg() << "\n";
                printStatus(lg());
            }
        }
        int ierr = 0;
        // Wait until the condition changes.  The memory that is freed
        // without a signal is noticed after a short time.
        {
            struct timespec tsp; // the condition uses the real time clock
            (void) clock_gettime(CLOCK_REALTIME, &tsp);
            tsp.tv_nsec += 50000000L;
            if (tsp.tv_nsec >= 1000000000L) {
                tsp.tv_nsec -= 1000000000L;
                ++ tsp.tv_sec;
            }
            ierr = pthread_cond_timedwait(&cond, &mutex, &tsp);
        }
        -- nwaiting;
        if (ierr != 0 && ierr != ETIMEDOUT) {
            LOGGER(ibis::gVerbose > 2)
                << "Warning -- fileManager::unload failed to invoke "
                "pthread_cond_wait ... " << strerror(ierr);
            break; // get out of the while loop
        }
        current = time(0);
    } while (current < startTime+FASTBIT_MAX_WAIT_TIME); // while (...)

    // time-out
    if (maxBytes < sz+ibis::fileManager::totalBytes()) {
        if (ibis::gVerbose > 1) {
            ibis::util::logger lg;
            lg() << "Warning -- fileManager::unload time-out while waiting for "
                 << ibis::util::groupby1000(sz) << " byte"
                 << (sz>1 ? "s" : "") << " (totalBytes="
                 << ibis::util::groupby1000(ibis::fileManager::totalBytes())
                 << ", maxBytes=" << ibis::util::groupby1000(maxBytes) << ")";
            if (ibis::gVerbose > 3) {
                lg() << "\n";
                printStatus(lg());
                lg() << "\n";
            }
        }
        return -109;
    }
    else {
        return 0;
    }
} // ibis::fileManager::unload

/// Invoke the external cleanup function registered with the file manager.
void ibis::fileManager::invokeCleaners() const {
    const uint64_t before = ibis::fileManager::totalBytes();
    if (before == 0 || cleaners.empty()) return;

    LOGGER(ibis::gVerbose > 7)
        << "fileManager invoking registered external cleaners ...";
    for (cleanerList::const_iterator it = cleaners.begin();
         it != cleaners.end();
         ++it)
        (*it)->operator()();

    if (ibis::fileManager::totalBytes() < before) {
        LOGGER(ibis::gVerbose > 7)
            << "fileManager -- external cleaners reduce totalBytes from "
            << before << " to " << ibis::fileManager::totalBytes();
    }
    else if (ibis::gVerbose > 5) {
        ibis::util::logger lg;
        lg() << "fileManager -- external cleaners (" << cleaners.size()
             << ") did not reduce the total bytes ("
             << ibis::fileManager::totalBytes() << ")";
        if (ibis::gVerbose > 10) {
            lg() << "\n";
            printStatus(lg());
        }
    }
} // ibis::fileManager::invokeCleaners

/// To be used by clients that are aware of the memory usages of in-memory
/// objects since the in-memory objects based on ibis::fileManager::storage
/// does not produce signals when they are freed.
void ibis::fileManager::signalMemoryAvailable() const {
    ibis::util::mutexLock lock(&mutex, "fileManager::signalMemoryAvailable");
    if (nwaiting > 0) {
        int ierr =
            pthread_cond_signal(&(ibis::fileManager::instance().cond));
        LOGGER(ierr != 0 && ibis::gVerbose >= 0)
            << "Warning -- fileManager::signalMemoryAvailable received code "
            << ierr << " from pthread_cond_signal";
    }
} // ibis::fileManager::signalMemoryAvailable

// /// Constructor.  It attempts to acquire the lock and records whether a
// /// write lock was acquired as a boolean variable.  The function isLocked
// /// returns whether the lock has been acquired.
// ibis::fileManager::softWriteLock::softWriteLock(const char* m)
//     : mesg(m),
//       locked_(pthread_rwlock_trywrlock(&(ibis::fileManager::instance().lock))) {
//     if (locked_ == 0) {
//      LOGGER(ibis::gVerbose > 9)
//          << "fileManager::softWriteLock acquired the write lock ("
//          << static_cast<const void*>(&(ibis::fileManager::instance().lock))
//          << ") for " << m;
//     }
//     else {
//      LOGGER(ibis::gVerbose >= 0)
//          << "Warning -- fileManager::softWriteLock failed to acquire "
//          "the write lock ("
//          << static_cast<const void*>(&(ibis::fileManager::instance().lock))
//          << ") for " << m << ", error code = " << locked_;
//     }
// }

// /// Destructor.
// ibis::fileManager::softWriteLock::~softWriteLock() {
//     if (locked_ == 0) {
//      int ierr = pthread_rwlock_unlock(&(ibis::fileManager::instance().lock));
//      if (0 == ierr) {
//          LOGGER(ibis::gVerbose > 9)
//              << "fileManager::softWriteLock released the write lock ("
//              << static_cast<const void*>
//              (&(ibis::fileManager::instance().lock)) << ") for "
//              << mesg;
//      }
//      else {
//          LOGGER(ibis::gVerbose >= 0)
//              << "Warning -- fileManager::softWriteLock failed to release "
//              "the write lock (" << static_cast<const void*>
//              (&(ibis::fileManager::instance().lock))
//              << ") for " << mesg << " with the error code "
//              << ierr << " -- " << strerror(ierr);
//      }
//     }
// }

//////////////////////////////////////////////////////////////////////
// functions for the buffer template
//
/// Constructor.  The incoming argument is the number of elements to be
/// allocated.  If it is zero, the default is to use 16 MB of space, and
/// the number of elements is 16 million divided by the size of the
/// element.  If it fails to allocate the requested memory, it will reduce
/// the number of elements by a half and then by a quarter for a total of
/// seven times.  If it failed all eight tries, it will set the buffer
/// address to nil and the number of elements to zero.  It also check to
/// make sure it does not use more than 1/4th of free memory.  The buffer
/// may contain no elements at all if there is insufficient amount of
/// memory to use.  The caller should always check that buffer.size() > 0
/// and buffer.address() != 0.
template <typename T>
ibis::fileManager::buffer<T>::buffer(size_t sz) : buf(0), nbuf(sz) {
    size_t nfree = ibis::fileManager::bytesFree();
    if (nfree > 0x80000000UL) // will not use more than 2GB for a buffer
        nfree = 0x80000000UL;
    // There is always a small buffer, whatever is in the cache.  Most callers
    // read a file with it: without a buffer they read nothing, which looks
    // like the end of the file.
    if (nfree < 4194304)
        nfree = 4194304;
    if (nbuf == 0) {
        nbuf = 16777216/sizeof(T); // preferred buffer size is 16 MB
        if (nbuf*sizeof(T) > (nfree >> 2)) {
            nbuf = (nfree >> 2) / sizeof(T);
        }
        if (nbuf == 0) return;
    }
    try {buf = new T[nbuf];}
    catch (const std::bad_alloc&) { // 1
        nbuf >>= 1; // reduce the size by half and try again
        if (nbuf == 0) return;
        try {buf = new T[nbuf];}
        catch (const std::bad_alloc&) { // 2
            nbuf >>= 2; // reduce the size by a quarter and try again
            if (nbuf == 0) return;
            try {buf = new T[nbuf];}
            catch (const std::bad_alloc&) { // 3
                nbuf >>= 2; // reduce the size by a quarter and try again
                if (nbuf == 0) return;
                try {buf = new T[nbuf];}
                catch (const std::bad_alloc&) { // 4
                    nbuf >>= 2;
                    if (nbuf == 0) return;
                    try {buf = new T[nbuf];}
                    catch (const std::bad_alloc&) { // 5
                        nbuf >>= 2;
                        if (nbuf == 0) return;
                        try {buf = new T[nbuf];}
                        catch (const std::bad_alloc&) { // 6
                            nbuf >>= 2;
                            if (nbuf == 0) return;
                            try {buf = new T[nbuf];}
                            catch (const std::bad_alloc&) { // 7
                                nbuf >>= 2;
                                if (nbuf == 0) return;
                                try {buf = new T[nbuf];}
                                catch (const std::bad_alloc&) { // 8
                                    nbuf = 0;
                                    buf = 0;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (nbuf > 0) {
        std::string evt = "fileManager::buffer";
        if (ibis::gVerbose > 8) {
            evt += '<';
            evt += typeid(T).name();
            evt += '>';
            std::ostringstream oss;
            oss << "(" << static_cast<void*>(buf) << ", " << nbuf << ")";
            evt += oss.str();
        }
        ibis::fileManager::increaseUse(nbuf*sizeof(T), evt.c_str());
    }
} // ibis::fileManager::buffer::ctor

template<typename T>
ibis::fileManager::buffer<T>::~buffer() {
    if (buf != 0) {
        delete [] buf;

        std::string evt = "fileManager::buffer";
        if (ibis::gVerbose > 6) {
            evt += '<';
            evt += typeid(T).name();
            evt += '>';
            std::ostringstream oss;
            oss << "(" << static_cast<void*>(buf) << ", " << nbuf << ")";
            evt += oss.str();
        }
        ibis::fileManager::decreaseUse(nbuf*sizeof(T), evt.c_str());
    }
} // ibis::fileManager::buffer::dtor

/// Increase the number of elements can be stored in the buffer to sz.  If
/// the input size is 0, it doubles the current size.  If the input value
/// is not 0 but less than the current size, nothing is done.  It return
/// the number of elements can be stored.  Since a buffer is intended to be
/// for temporary storage, the existing content is not copied when
/// reallocating new memory.  It will not allocate more than 2GB of memory.
template<typename T>
size_t ibis::fileManager::buffer<T>::resize(size_t sz) {
    size_t nfree = ibis::fileManager::bytesFree();
    if (nfree > 0x80000000) // will not use more than 2GB for a buffer
        nfree = 0x80000000;
    if (sz == 0) sz = nbuf + nbuf;
    if (sz == 0) sz = 2048;
    if (sz > nbuf && nfree/sizeof(T) >= sz) {
        std::string evt = "fileManager::buffer";
        if (ibis::gVerbose > 6) {
            evt += '<';
            evt += typeid(T).name();
            evt += '>';
            std::ostringstream oss;
            oss << "::resize(" << sz << ")";
            evt += oss.str();
        }
        T* tmp = new T[sz];
        if (tmp != 0) {
            delete [] buf;
            buf = tmp;

            ibis::fileManager::increaseUse((sz-nbuf)*sizeof(T), evt.c_str());
            nbuf = sz;
        }
        else {
            LOGGER(ibis::gVerbose > 1)
                << evt << " failed to allocate a new array with " << sz
                << " elements, keeping existing content";
        }
    }
    return nbuf;
} // ibis::fileManager::buffer<T>::resize

// explicit template instantiation required
template class ibis::fileManager::buffer<char>;
template class ibis::fileManager::buffer<signed char>;
template class ibis::fileManager::buffer<unsigned char>;
template class ibis::fileManager::buffer<float>;
template class ibis::fileManager::buffer<double>;
template class ibis::fileManager::buffer<int16_t>;
template class ibis::fileManager::buffer<uint16_t>;
template class ibis::fileManager::buffer<int32_t>;
template class ibis::fileManager::buffer<uint32_t>;
template class ibis::fileManager::buffer<int64_t>;
template class ibis::fileManager::buffer<uint64_t>;

//////////////////////////////////////////////////////////////////////
// functions for the storage class
//
/// Constructor.  Allocate no real storage.
ibis::fileManager::storage::storage()
    : name(), m_begin(0), m_end(0), nacc(0), nref() {
    LOGGER(ibis::gVerbose > 8)
        << "fileManager::storage(" << static_cast<void*>(this) << ", "
        << static_cast<void*>(m_begin) << ") initialization completed";
}

/// Wrap user provided memory into a storage object.  It does not copy the
/// content, thus the user-provided memory must not be freed while this
/// object is in use.
ibis::fileManager::storage::storage(char* addr, size_t num)
    : name(addr!=0 ? new char[1] : 0), m_begin(addr),
      m_end(addr!=0 ? addr+num : 0), nacc(0), nref() {
    if (name != 0)
        *name = 0;
    LOGGER(ibis::gVerbose > 8)
        << "fileManager::storage(" << static_cast<void*>(this) << ", "
        << static_cast<const void*>(m_begin)
        << ") initialization completed wrapping " << num
        << " byte" << (num>1?"s":"");
} // ibis::fileManager::storage::storage

/// Constructor.  Allocate storage for an array of the specified size (in
/// bytes).
ibis::fileManager::storage::storage(size_t n)
    : name(0), m_begin(0), m_end(0), nacc(0), nref() {
    LOGGER(ibis::gVerbose > 15)
        << "fileManager::storage::storage(" << n << ") ...";
    if (n == 0) n = 8; // give 8 bytes if asks for 0
    if (! ibis::fileManager::haveRoom(n)) {
#ifdef FASTBIT_RECURSIVE_UNLOAD
        ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                  "fileManager::storage::ctor");
        int ierr = ibis::fileManager::instance().unload(n);
        if (ierr < 0) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- fileManager::storage::ctor failed to find "
                << ibis::util::groupby1000(n) << " bytes of space in memory, "
                << "totalBytes = " << ibis::fileManager::totalBytes()
                << ", maxBytes = " << ibis::fileManager::maxBytes
                << IBIS_FILE_LINE;
            throw ibis::bad_alloc("storage::ctor(memory) bad_alloc @ loc1"
                                  IBIS_FILE_LINE);
        }
#else
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage::ctor failed to find "
            << ibis::util::groupby1000(n) << " bytes of space in memory, "
            << "totalBytes = " << ibis::fileManager::totalBytes()
            << ", maxBytes = " << ibis::fileManager::maxBytes
            << IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(memory) bad_alloc @ loc2"
                              IBIS_FILE_LINE);
#endif
    }
    m_begin = static_cast<char*>(malloc(n));
    if (m_begin == 0) { // failed to allocate memory
#ifdef FASTBIT_RECURSIVE_UNLOAD
        LOGGER(ibis::gVerbose > 2)
            << "fileManager::storage::ctor failed malloc(" << n
            << "), will attempt to free some memory";
        {
            ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                      "fileManager::storage::ctor");
            if (0 > ibis::fileManager::instance().unload(0)) {
                LOGGER(ibis::gVerbose >= 0)
                    << "Warning -- fileManager::storage::ctor failed to "
                    "unload space, "
                    << "totalBytes = " << ibis::fileManager::totalBytes()
                    << ", maxBytes = " << ibis::fileManager::maxBytes
                    << IBIS_FILE_LINE;
                throw ibis::bad_alloc("storage::ctor(memory) bad_alloc @ loc3"
                                      IBIS_FILE_LINE);
            }
        }
        m_begin = static_cast<char*>(malloc(n));
        if (m_begin == 0) {
            if (ibis::gVerbose >= 0) {
                ibis::util::logger lg;
                lg() << "Warning -- fileManager::storage failed to malloc "
                     << ibis::util::groupby1000(n)
                     << " bytes of storage on retry"
                     << IBIS_FILE_LINE;
                if (ibis::gVerbose > 1) {
                    lg() << "\n";
                    // dump the current list of files
                    ibis::fileManager::instance().printStatus(lg());
                }
            }
            throw ibis::bad_alloc("storage::ctor(memory) bad_alloc @ loc4"
                                  IBIS_FILE_LINE);
        }
#else
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage::ctor failed to find "
            << ibis::util::groupby1000(n) << " bytes of space in memory"
            << IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(memory) bad_alloc @ loc5"
                              IBIS_FILE_LINE);
#endif
    }
    // malloc was a success
    m_end = m_begin + n;
    std::string evt = "fileManager::storage";
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(this) << ", "
            << static_cast<void*>(m_begin) << ")";
        evt += oss.str();
    }
    ibis::fileManager::increaseUse(n, evt.c_str());
    LOGGER(ibis::gVerbose > 8)
        << evt << " initialization completed with " << n << " element"
        << (n>1?"s":"");
} // ibis::fileManager::storage::storage

/// Constructor.  Read part of a file from [begin, end).
ibis::fileManager::storage::storage(const char* fname,
                                    const off_t begin,
                                    const off_t end)
    : name(0), m_begin(0), m_end(0), nacc(0), nref() {
    if (fname == 0 || *fname == 0 || end <= begin) return;

    long nbytes = end - begin;
    off_t ierr = read(fname, begin, end);
    if (ierr == nbytes) {
        LOGGER(ibis::gVerbose > 8)
            << "fileManager::storage(" << static_cast<void*>(this) << ", "
            << static_cast<void*>(m_begin)
            << ") initialization completed by reading from " << fname
            << " [" << begin << ", " << end << ')';
    }
    else {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage expected to read " << nbytes
            << " byte" << (nbytes > 1 ? "s" : "") << " from " << fname
            << ", but only read " << ierr << IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(file segement) bad_alloc"
                              IBIS_FILE_LINE);
    }
} // ibis::fileManager::storage::storage

/// Constructor.  Read part of a open file, from [begin, end).  The file 
ibis::fileManager::storage::storage(const int fdes,
                                    const off_t begin,
                                    const off_t end)
    : name(0), m_begin(0), m_end(0), nacc(0), nref() {
    if (fdes < 0 || end <= begin) return;

    off_t nbytes = end - begin;
    off_t ierr = read(fdes, begin, end);
    if (ierr == nbytes) {
        LOGGER(ibis::gVerbose > 8)
               << "fileManager::storage(" << static_cast<void*>(this) << ", "
               << static_cast<void*>(m_begin)
               << ") initialization completed by reading from file descriptor "
               << fdes << " [" << begin << ", " << end << ')';
    }
    else {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager expected to read " << nbytes << " byte"
            << (nbytes > 1 ? "s" : "") << " from file descriptor " << fdes
            << ", but only read " << ierr << IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(file segement) bad_alloc"
                              IBIS_FILE_LINE);
    }
} // ibis::fileManager::storage::storage

/// Copy constructor.  Copy the values between begin and end [begin, end).
ibis::fileManager::storage::storage(const char* begin, const char* end)
    : name(0), m_begin(0), m_end(0), nacc(0), nref() {
    if (end <= begin) return;
    LOGGER(ibis::gVerbose > 15)
        << "fileManager::storage::storage(" << static_cast<const void*>(begin)
        << ", " << static_cast<const void*>(end) << ") ...";
    int64_t nbytes = end - begin;
    if (! ibis::fileManager::haveRoom(nbytes)) {
#ifdef FASTBIT_RECURSIVE_UNLOAD
        ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                  "fileManager::storage::ctor");
        int ierr = ibis::fileManager::instance().unload(nbytes);
        if (ierr < 0) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- fileManager::storage failed to find "
                << ibis::util::groupby1000(nbytes)
                << " bytes of space to copy from "
                << static_cast<const void*>(begin)
                << IBIS_FILE_LINE;
            throw ibis::bad_alloc("storage::ctor(copy memory) bad_alloc"
                                  IBIS_FILE_LINE);
        }
#else
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage::ctor failed to find "
            << ibis::util::groupby1000(nbytes) << " bytes of space in memory"
            IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(copy memory) bad_alloc"
                              IBIS_FILE_LINE);
#endif
    }
    m_begin = static_cast<char*>(malloc(nbytes));
    if (m_begin == 0) { // memory allocation failed
#ifdef FASTBIT_RECURSIVE_UNLOAD
        LOGGER(ibis::gVerbose > 2)
            << "fileManager::storage::ctor failed malloc(" << nbytes
            << "), will attempt to free some memory";
        {
            ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                      "fileManager::storage::ctor");
            if (0 > ibis::fileManager::instance().unload(0)) {
                LOGGER(ibis::gVerbose >= 0)
                    << "Warning -- fileManager::storage failed to unload "
                    " space for copying from "
                    << static_cast<const void*>(begin)
                    << IBIS_FILE_LINE;
                throw ibis::bad_alloc("storage::ctor(copy memory) bad_alloc"
                                      IBIS_FILE_LINE);
            }
        }
        m_begin = static_cast<char*>(malloc(nbytes));
        if (m_begin == 0) { // second failure
            if (ibis::gVerbose >= 0) {
                ibis::util::logger lg;
                lg() << "Warning -- fileManager copy constructor "
                    "failed to allocate " << ibis::util::groupby1000(nbytes)
                     << " bytes" IBIS_FILE_LINE "\n";
                if (ibis::gVerbose > 2) // dump the current list of files
                    ibis::fileManager::instance().printStatus(lg());
            }
            throw ibis::bad_alloc("storage::ctor(copy memory) bad_alloc"
                                  IBIS_FILE_LINE);
        }
#else
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage::ctor failed to find "
            << ibis::util::groupby1000(nbytes) << " bytes of space in memory"
            IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(copy memory) bad_alloc"
                              IBIS_FILE_LINE);
#endif
    }
    // success
    (void)memcpy(m_begin, begin, nbytes);
    m_end = m_begin + nbytes;
    std::string evt = "fileManager::storage";
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(this) << ", "
            << static_cast<const void*>(m_begin) << ")";
        evt += oss.str();
    }
    ibis::fileManager::increaseUse(nbytes, evt.c_str());
    LOGGER(ibis::gVerbose > 8)
        << evt << " initialization completed by copying from "
        << static_cast<const void*>(begin) << " to "
        << static_cast<const void*>(end);
} // ibis::fileManager::storage::storage

/// Copy constructor.  Make an in-memory copy.
ibis::fileManager::storage::storage(const ibis::fileManager::storage& rhs)
    : name(0), m_begin(0), m_end(0), nacc(0), nref() {
    LOGGER(ibis::gVerbose > 15)
        << "fileManager::storage::storage(" << static_cast<const void*>(&rhs)
        << ") ... start copying";
    uint64_t nbytes = rhs.size();
    if (nbytes == 0) return;

    if (! ibis::fileManager::haveRoom(nbytes)) {
#ifdef FASTBIT_RECURSIVE_UNLOAD
        ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                  "fileManager::storage::ctor");
        int ierr = ibis::fileManager::instance().unload(nbytes);
        if (ierr < 0) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- fileManager::storage failed to find "
                << ibis::util::groupby1000(nbytes)
                << " bytes of space to make an in-memory copy" IBIS_FILE_LINE;
            throw ibis::bad_alloc("storage::ctor(copy) bad_alloc" IBIS_FILE_LINE);
        }
#else
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage::ctor failed to find "
            << ibis::util::groupby1000(nbytes) << " bytes of space in memory"
            IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(copy) bad_alloc" IBIS_FILE_LINE);
#endif
    }
    m_begin = static_cast<char*>(malloc(nbytes));
    if (m_begin == 0) { // failed to allocate memory
#ifdef FASTBIT_RECURSIVE_UNLOAD
        LOGGER(ibis::gVerbose > 2)
            << "fileManager::storage::ctor failed malloc(" << nbytes
            << "), will attempt to free some memory";
        {
            ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex,
                                      "fileManager::storage::ctor");
            if (0 > ibis::fileManager::instance().unload(0)) {
                LOGGER(ibis::gVerbose >= 0)
                    << "Warning -- fileManager::storage failed to unload "
                    "space to make an in-memory copy" IBIS_FILE_LINE;
                throw ibis::bad_alloc("storage::ctor(copy) bad_alloc"
                                      IBIS_FILE_LINE);
            }
        }
        m_begin = static_cast<char*>(malloc(nbytes));
        if (m_begin == 0) { // second failure
            if (ibis::gVerbose >= 0) {
                ibis::util::logger lg;
                lg() << "Warning -- fileManager copy constructor "
                    "failed to allocate " << ibis::util::groupby1000(nbytes)
                     << " bytes" IBIS_FILE_LINE "\n";
                if (ibis::gVerbose > 2) // dump the current list of files
                    ibis::fileManager::instance().printStatus(lg());
            }
            throw ibis::bad_alloc("storage::ctor(copy) bad_alloc" IBIS_FILE_LINE);
        }
#else
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- fileManager::storage::ctor failed to find "
            << ibis::util::groupby1000(nbytes) << " bytes of space in memory"
            << IBIS_FILE_LINE;
        throw ibis::bad_alloc("storage::ctor(copy) bad_alloc" IBIS_FILE_LINE);
#endif
    }
    // success
    (void)memcpy(static_cast<void*>(m_begin),
                 static_cast<void*>(rhs.m_begin), nbytes);
    m_end = m_begin + nbytes;
    std::string evt = "fileManager::storage";
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(this) << ", "
            << static_cast<void*>(m_begin) << ")";
        evt += oss.str();
    }
    ibis::fileManager::increaseUse(nbytes, evt.c_str());
    LOGGER(ibis::gVerbose > 8)
        << evt << " initialization completed by copying from storage object "
        << static_cast<const void*>(&rhs);
} // ibis::fileManager::storage::storage

/// Assignment operator.  Make an in-memory copy through the copy
/// constructor.
ibis::fileManager::storage&
ibis::fileManager::storage::operator=
(const ibis::fileManager::storage& rhs) {
    storage tmp(rhs);
    swap(tmp);
    return *this;
} // ibis::fileManager::storage::operator=

/// Copy function.  Make an in-meory copy following the copy-and-swap idiom.
void ibis::fileManager::storage::copy
(const ibis::fileManager::storage& rhs) {
    ibis::fileManager::storage cp(rhs);
    swap(cp);
} // ibis::fileManager::storage::copy

/// Enlarge the current storage object.  It increases the memory reserved
/// to the specified size (in bytes) or by 61.8% if nelm is zero.  It does
/// nothing if the requested size is less than the current size but not
/// zero.  This implementation uses the copy-and-swap idiom.
void ibis::fileManager::storage::enlarge(size_t nelm) {
    const size_t oldsize = size();
    if (nelm == 0)
        nelm = (oldsize<1024 ? oldsize+oldsize :
                static_cast<uint32_t>(1.6180339887498948482*oldsize));
    if (oldsize < nelm || nref() > 1 || name != 0) {
        ibis::fileManager::storage cp(nelm);
        if (oldsize > 0)
            memcpy(cp.m_begin, m_begin, oldsize);
        swap(cp);
    }
} // ibis::fileManager::storage::enlarge

/// Actually freeing the storage allocated.  The storage object is
/// reference counted (through the variable nref).  If the reference count
/// is not zer0, this function will only print a warning message, but will
/// not actually attempt to free the memory.
///
/// @note When name is not nil, but *name == 0, then the pointer is given
/// by the user and the user is responsible for freeing the memory.
void ibis::fileManager::storage::clear() {
    std::string evt = "fileManager::storage";
    if (nref() > 0) {
        LOGGER(ibis::gVerbose > 3)
            << "Warning -- " << evt << " -- storage object at 0x"
            << static_cast<void*>(m_begin) << " busy (nref=" << nref() << ")";
        return;
    }
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(this) << ", "
            << static_cast<void*>(m_begin);
        if (name)
            oss << ", " << name;
        oss << ")";
        evt += oss.str();
    }

    if (name == 0 || *name != 0) {
        ibis::fileManager::decreaseUse(size(), evt.c_str());
        free(m_begin);
    }
    m_begin = 0;
    m_end = 0;
    nacc = 0;
    if (name) {
        delete [] name;
        name = 0;
    }
    LOGGER(ibis::gVerbose > 8) << evt << " cleared";
} // ibis::fileManager::storage::clear

/// The caller is to take control of memory and responsible for freeing it
/// after use.  It can only proceed if there is no other accesses to this
/// object.
void* ibis::fileManager::storage::release() {
    std::string evt = "fileManager::storage";
    if (nref() > 1) {
        LOGGER(ibis::gVerbose > 3)
            << "Warning -- " << evt << " -- storage object at 0x"
            << static_cast<void*>(m_begin) << " busy (nref=" << nref() << ")";
        return 0;
    }
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(this) << ", "
            << static_cast<void*>(m_begin);
        if (name)
            oss << ", " << name;
        oss << ")";
        evt += oss.str();
    }
    if (nref() > 0)
        ibis::fileManager::decreaseUse(size(), evt.c_str());

    void *ret = m_begin;
    m_begin = 0;
    m_end = 0;
    nacc = 0;
    if (name) {
        delete [] name;
        name = 0;
    }
    LOGGER(ibis::gVerbose > 8) << evt << " releaseed";
    return ret;
} // ibis::fileManager::storage::release

/// Print information about the storage object to the specified output
/// stream.
void ibis::fileManager::storage::printStatus(std::ostream& out) const {
    if (name)
        out << "file name       \"" << name << "\"\n";
    out << "storage @ " << static_cast<const void*>(this) << ", "
        << static_cast<const void*>(m_begin);
    if (m_begin != 0 && m_end > m_begin) {
        out << ", 1st 32 bits = " << std::hex
            << *reinterpret_cast<uint32_t*>(m_begin) << std::dec;
        if (m_end >= m_begin+8)
            out << ", 1st 64 bits = " << std::hex
                << *reinterpret_cast<uint64_t*>(m_begin) << std::dec;
    }
    out << "\n# of bytes      " << size()
        << "\t# of past acc   " << nacc
        << "\t# of active acc " << nref() << std::endl;
} // ibis::fileManager::storage::printStatus

/// Read a part of a file.  The file name is given as the first argument
/// fname, and the range [begin, end) is specified in bytes.  Return the
/// number of bytes read.
off_t ibis::fileManager::storage::read(const char* fname,
                                       const off_t begin,
                                       const off_t end) {
    int64_t nread = 0;
    if (fname == 0 || *fname == 0 || nref() > 1) return -1;
    if (end <= begin) return nread;

    ibis::horometer timer;
    if (ibis::gVerbose > 7)
        timer.start();

    std::string evt = "fileManager::storage::read";
    if (ibis::gVerbose > 0) {
        std::ostringstream oss;
        oss << "(" << "fname=" << fname << ", begin=" << begin << ", end="
            << end << ")";
        evt += oss.str();
    }
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " failed to open the named file";
        return -2;
    }
    IBIS_BLOCK_GUARD(UnixClose, fdes);
#if defined(_WIN32) && defined(_MSC_VER)
    (void)_setmode(fdes, _O_BINARY);
#endif

    int64_t nbytes = end - begin;
    if (m_begin == 0 || m_end < nbytes+m_begin) { // not enough space
        enlarge(nbytes);
    }

    if (ibis::zfile::isCompressed(fdes)) {
        nread = ibis::zfile::readRange(fdes, begin, end, m_begin);
    }
    else {
        nread = UnixSeek(fdes, begin, SEEK_SET);
        if (nread != begin) {
            LOGGER(ibis::gVerbose > 2)
                << "Warning -- " << evt << " failed to seek to " << begin
                << " ... " << (errno!=0 ? strerror(errno) : "???");
            return 0;
        }

        nread = ibis::util::read(fdes, m_begin, nbytes);
    }
    if (nread == nbytes) {
        ibis::fileManager::instance().recordPages(begin, end);
        if (ibis::gVerbose > 7) {
            timer.stop();
            double tcpu = timer.CPUTime();
            double treal = timer.realTime();
            double rt1 = tcpu > 0 ? (1e-6*nbytes/tcpu) : 0.0;
            double rt2 = treal > 0 ? (1e-6*nbytes/treal) : 0.0;
            LOGGER(ibis::gVerbose > 7)
                << evt << " -- read " << nbytes << " bytes in "
                << treal << " sec(elapsed) [" << tcpu
                << " sec(CPU)] at a speed of "
                << std::setprecision(3) << rt2 << " MB/s ["
                << std::setprecision(3) << rt1 << "]";
        }
    }
    else {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " allocated " << nbytes
            << " bytes at "     << static_cast<const void*>(m_begin)
            << ", but only read " << nread;
    }
    return nread;
} // ibis::fileManager::storage::read

/// Read part of a open file [begin, end).  Return the number of bytes read.
off_t ibis::fileManager::storage::read(const int fdes,
                                       const off_t begin,
                                       const off_t end) {
    off_t nread = 0;
    if (nref() > 1) return -1;
    if (fdes < 0 || end <= begin) return nread;

    ibis::horometer timer;
    if (ibis::gVerbose > 7)
        timer.start();

    std::string evt = "fileManager::storage::read";
    if (ibis::gVerbose > 0) {
        std::ostringstream oss;
        oss << "(" << "fdes=" << fdes << ", begin=" << begin << ", end="
            << end << ")";
        evt += oss.str();
    }
    off_t nbytes = end - begin;
    if (m_begin == 0 || m_end < nbytes+m_begin) { // not enough space
        enlarge(nbytes);
    }

    if (ibis::zfile::isCompressed(fdes)) {
        nread = ibis::zfile::readRange(fdes, begin, end, m_begin);
    }
    else {
        nread = UnixSeek(fdes, begin, SEEK_SET);
        if (nread != begin) {
            LOGGER(ibis::gVerbose > 2)
                << "Warning -- " << evt << " failed to seek to " << begin
                << " ... " << (errno!=0 ? strerror(errno) : "???");
            return 0;
        }

        nread = ibis::util::read(fdes, m_begin, nbytes);
    }
    if (nread == nbytes) {
        ibis::fileManager::instance().recordPages(begin, end);
        if (ibis::gVerbose > 7) {
            timer.stop();
            double tcpu = timer.CPUTime();
            double treal = timer.realTime();
            double rt1 = tcpu > 0 ? (1e-6*nbytes/tcpu) : 0.0;
            double rt2 = treal > 0 ? (1e-6*nbytes/treal) : 0.0;
            LOGGER(ibis::gVerbose > 7)
                << evt << " -- read " << nbytes << " bytes in "
                << treal << " sec(elapsed) [" << tcpu
                << " sec(CPU)] at a speed of "
                << std::setprecision(3) << rt2 << " MB/s ["
                << std::setprecision(3) << rt1 << "]";
        }
    }
    else {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " allocated " << nbytes
            << " bytes at "     << static_cast<const void*>(m_begin)
            << ", but only read " << nread;
    }
    return nread;
} // ibis::fileManager::storage::read

void ibis::fileManager::storage::write(const char* file) const {
    size_t n, i;
    FILE *in = fopen(file, "wb");
    if (in == 0) {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- storage::write failed to open file \""
            << file << "\" ... "
            << (errno!=0 ? strerror(errno) : "no free stdio stream");
        return;
    }

    n = m_end - m_begin;
    i = fwrite(static_cast<void*>(m_begin), 1, n, in);
    fclose(in); // close the file
    if (i != n) {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- storage::write expects to write "
            << n << " bytes to \"" << file << "\", but only wrote " << i;
        remove(file); // remove the file
    }
} // ibis::fileManager::storage::write

/// Record a new active reference to this object.
void ibis::fileManager::storage::beginUse() {
    ++ nref;
#if defined(DEBUG) || defined(_DEBUG)
    LOGGER(ibis::gVerbose > 9)
        << "DEBUG -- fileManager::storage(" << static_cast<const void*>(this)
        << ", " << static_cast<const void*>(m_begin)
        << ") increased nref to " << nref();
#endif
}

/// Record the termination of an active reference.
void ibis::fileManager::storage::endUse() {
    -- nref;
    ++ nacc;
#if defined(DEBUG) || defined(_DEBUG)
    LOGGER(ibis::gVerbose > 9)
        << "DEBUG -- fileManager::storage(" << static_cast<const void*>(this)
        << ", " << static_cast<const void*>(m_begin)
        << ") decreased nref to " << nref()
        << " (nacc = " << nacc << ')';
#endif
}

////////////////////////////////////////////////////////////////////////
// member functions of fileManager::roFile (the read-only file)
//
// the counters nref and nacc should be modified under the control of some
// mutex lock -- however doing so will significantly increate the execution
// time of these simple functions.  Currently we do not use this approach
// but rely on the fact that we should get the access counts correctly.
//
/// Constructor.
ibis::fileManager::roFile::roFile()
    : storage(), opened(0), lastUse(0), mapped(0) {
#if defined(_WIN32) && defined(_MSC_VER)
    fdescriptor = INVALID_HANDLE_VALUE;
    fmap = INVALID_HANDLE_VALUE;
    map_begin = 0;
#elif (HAVE_MMAP+0 > 0)
    fdescriptor = -1;
    fsize = 0;
    map_begin = 0;
#endif
}

/// Start using a file.  Increments the active reference.
void ibis::fileManager::roFile::beginUse() {
    // acquire a read lock
    // if (name != 0) {
    //  ibis::fileManager::instance().gainReadAccess(name);
    // }
    lastUse = time(0);
    ++ nref;
#if defined(DEBUG) || defined(_DEBUG)
    LOGGER(ibis::gVerbose > 10)
        << "DEBUG -- fileManager::roFile(" << static_cast<const void*>(this)
        << ", " << static_cast<const void*>(m_begin) << ", "
        << (name ? name : "") << ") increased nref to " << nref();
#endif
} // ibis::fileManager::roFile::beginUse

/// Stop using a file.  Decrement the active reference count.
void ibis::fileManager::roFile::endUse() {
    const uint32_t nr0 = -- nref; // number of current references
    ++ nacc; // number of past accesses
#if defined(DEBUG) || defined(_DEBUG)
    LOGGER(ibis::gVerbose > 9)
        << "DEBUG -- fileManager::roFile(" << static_cast<const void*>(this)
        << ", " << static_cast<const void*>(m_begin) << ", "
        << (name ? name : "") << ") decreased nref to " << nref()
        << " (nacc = " << nacc << ')';
#endif

    // relinquish the read lock
    if (name != 0) {
        //ibis::fileManager::instance().releaseAccess(name);
        // signal to ibis::fileManager that this file is ready for deletion
        if (nr0 == 0)
            pthread_cond_signal(&(ibis::fileManager::instance().cond));
    }
} // ibis::fileManager::roFile::endUse

/// Freeing the storage allocated.  It will only proceed if there is no
/// active reference to it.
void ibis::fileManager::roFile::clear() {
    std::string evt = "fileManager::roFile";
    if (ibis::gVerbose > 6) {
        std::ostringstream oss;
        oss << "(" << static_cast<void*>(this) << ", "
            << static_cast<void*>(m_begin);
        if (name)
            oss << ", " << name;
        oss << ")";
        evt += oss.str();
    }
    if (nref() > 0) {
        LOGGER(ibis::gVerbose > 3)
            << "Warning -- " << evt << " can not clear storage at "
            << static_cast<const void*>(m_begin) << " (nref=" << nref() << ')';
        return;
    }

    size_t sz = size();
    ibis::fileManager::decreaseUse(sz, evt.c_str());
    if (mapped == 0) {
        free(m_begin);
    }
    else {
#if defined(_WIN32) && defined(_MSC_VER)
        UnmapViewOfFile(map_begin);
        CloseHandle(fmap);
        CloseHandle(fdescriptor);
#elif (HAVE_MMAP+0 > 0)
        munmap((caddr_t)map_begin, fsize);
        UnixClose(fdescriptor);
#endif
    }

    if (name != 0) {
        delete [] name;
        name = 0;
    }

    m_end = 0;
    m_begin = 0;
} // ibis::fileManager::roFile::clear

/// Disconnect the storage object from the file.  This can only be done for
/// a file whose content has been read into memory, not for a mapped file.
///
/// It returns 0 or a positive value to indicate success, otherwise it
/// returns a negative number to indicate error.
int ibis::fileManager::roFile::disconnectFile() {
    if (name == 0 || *name == 0) return 0; // nothing to do, success
    if (mapped > 0) return -1; // can not do it

    if (m_begin != 0) {
        ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex, name);
        ibis::fileManager::instance().unrecordFile(this);
    }

    delete [] name;
    name = 0;
    return 0;
} // ibis::fileManager::roFile::disconnectFile

void ibis::fileManager::roFile::printStatus(std::ostream& out) const {
    if (name) 
        out << "file name: " << name << "\n";
    printBody(out);
} // ibis::fileManager::roFile::printStatus

void ibis::fileManager::roFile::printBody(std::ostream& out) const {
    char tstr0[28], tstr1[28];
    ibis::util::secondsToString(opened, tstr0);
    ibis::util::secondsToString(lastUse, tstr1);
    out << "storage @ " << static_cast<const void*>(this) << ", "
        << static_cast<const void*>(m_begin);
    if (m_begin != 0 && m_end > m_begin) {
        out << ", 1st 32 bits = " << std::hex
            << *reinterpret_cast<uint32_t*>(m_begin) << std::dec;
        if (m_end >= m_begin+8)
            out << ", 1st 64 bits = " << std::hex
                << *reinterpret_cast<uint64_t*>(m_begin) << std::dec;
    }
#if (HAVE_MMAP+0 > 0)
    if (fdescriptor >= 0) {
        out << "\nfile descriptor " << fdescriptor
            << "\nfmap size       " << fsize
            << "\nbase address    " << map_begin;
    }
#elif defined(_WIN32) && defined(_MSC_VER)
    if (fdescriptor != INVALID_HANDLE_VALUE) {
        out << "\nfile descriptor " << fdescriptor
            << "\nfmap handle     " << fmap
            << "\nbase address    " << map_begin;
    }
#endif
    out << "\nmapped          " << (mapped?"y":"n")
        << "\topened at       " << tstr0
        << "\tlast used at    " << tstr1
        << "\n# of bytes      " << size()
        << "\t# of past acc   " << nacc
        << "\t# of active acc " << nref() << std::endl;
} // ibis::fileManager::roFile::printBody

void ibis::fileManager::roFile::read(const char* file) {
    if (file == 0 || *file == 0) return;
    if (nref() == 0) {
        if (name) {
            ibis::fileManager::instance().flushFile(name);
        }
        else {
            clear();
        }
    }
    else {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- fileManager::roFile "
            << static_cast<const void*>(this)
            << " is busy and cann't read new content";
        return;
    }
    doRead(file);
    if (m_begin != 0 && m_end > m_begin) {
        ibis::util::mutexLock lck(&ibis::fileManager::instance().mutex, file);
        ibis::fileManager::instance().recordFile(this);
    }
} // ibis::fileManager::roFile::read

/// Read the content of a file into memory.
void ibis::fileManager::roFile::doRead(const char* file) {
    size_t n, i;
    std::string evt = "fileManager::roFile";
    // first find out the size of the file
    Stat_T tmp;
    if (0 == UnixStat(file, &tmp)) { // get stat correctly
        n = tmp.st_size;
    }
    else {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- " << evt << " failed to find out the size of \""
            << file << "\"";
        return;
    }
    if (n >= ibis::zfile::HEADER_SIZE && ibis::zfile::isCompressed(file)) {
        // decompress the whole file into memory
        const int64_t lsz = ibis::zfile::logicalSize(file);
        if (lsz < 0) return;
        enlarge(lsz);
        const int64_t got = ibis::zfile::readRange(file, 0, lsz, m_begin);
        if (got != lsz) {
            LOGGER(ibis::gVerbose > 1)
                << "Warning -- " << evt << " failed to decompress \""
                << file << "\", readRange returned " << got;
            free(m_begin);
            m_begin = 0;
            m_end = 0;
            return;
        }
        ibis::fileManager::instance().recordPages(0, tmp.st_size);
        name = ibis::util::strnewdup(file);
        m_end = m_begin + lsz;
        opened = time(0);
        return;
    }

    int in = UnixOpen(file, OPEN_READONLY);
    if (in < 0) {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- " << evt << " failed to open file \"" << file
            << "\" ... " << (errno ? strerror(errno) : "no free stdio stream");
        return;
    }
    if (ibis::gVerbose > 5) {
        std::ostringstream oss;
        oss << "(" << static_cast<const void*>(this) << ", doRead " << file
            << ")";
        evt += oss.str();
    }

    // make sure there is enough storage
    enlarge(n);

#if defined(_WIN32) && defined(_MSC_VER)
    (void)_setmode(in, _O_BINARY);
#endif
    i = ibis::util::read(in, m_begin, n);
    ibis::fileManager::instance().recordPages(0, n);
    UnixClose(in); // close the file
    if (i == static_cast<size_t>(-1)) {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- " << evt << " encountered an error (errno=" << errno
            << ") while calling function read ... " << strerror(errno);
        free(m_begin);
        m_begin = 0;
        m_end = 0;
        return;
    }
    else if (i != n) {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- roFile::read(" << file << ") expects to read "
            << n << " bytes from, but only got " << i;
    }
    else {
        LOGGER(ibis::gVerbose > 6)
            <<"roFile::doRead -- read " << n << " bytes from file \""
            << file << "\" to " << static_cast<const void*>(m_begin);
    }
    name = ibis::util::strnewdup(file);
    m_end = m_begin + i;
    opened = time(0);
} // ibis::fileManager::roFile::doRead

/// Read a portion of a file into memory.
/// Do NOT record the name of the file.  This is different from the one that
/// read the whole file which automatically records the name of the file.
void ibis::fileManager::roFile::doRead(const char* file, off_t b, off_t e) {
    if (file == 0 || *file == 0 || b >= e)
        return;

    int64_t i;
    const int64_t n = e - b;
    int in = UnixOpen(file, OPEN_READONLY);
    if (in < 0) {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- roFile::read failed to open file \""
            << file << "\" ... "
            << (errno ? strerror(errno) : "no free stdio stream");
        return;
    }

    // make sure there is enough memory
    enlarge(n);

#if defined(_WIN32) && defined(_MSC_VER)
    (void)_setmode(in, _O_BINARY);
#endif
    if (ibis::zfile::isCompressed(in)) {
        i = ibis::zfile::readRange(in, b, e, m_begin);
    }
    else if (UnixSeek(in, b, SEEK_SET) != b) {
        i = -1;
    }
    else {
        i = ibis::util::read(in, m_begin, n);
    }
    ibis::fileManager::instance().recordPages(b, e);
    UnixClose(in); // close the file
    if (i == -1L) {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- roFile::read(" << file << ", " << b
            << ", %" << e << ") encountered an error (errno=" << errno 
            << ") calling function read ... " << strerror(errno);
        free(m_begin);
        m_begin = 0;
        m_end = 0;
        return;
    }
    else if (i != n) {
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- roFile::read(" << file << ", " << b << ", " << e
            << ") expects to read " << n << " bytes, but only got " << i;
    }
    else {
        LOGGER(ibis::gVerbose > 6)
            << "roFile::doRead -- read " << n << " bytes from file \""
            << file << "\"[" << b << ", " << e << ") to "
            << static_cast<const void*>(m_begin);
    }
    m_end = m_begin + i;
    opened = time(0);
} // ibis::fileManager::roFile::doRead

#if defined(HAVE_FILE_MAP)
void ibis::fileManager::roFile::mapFile(const char* file) {
    if (file == 0 || *file == 0) return;
    if (nref() == 0) {
        if (name) {
            ibis::fileManager::instance().flushFile(name);
        }
        clear();
    }
    else {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- fileManager::roFile " << static_cast<const void*>(this)
            << "is busy and cann't read new content";
        return;
    }
    Stat_T tmp;
    if (0 != UnixStat(file, &tmp)) { // get stat correctly
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- roFile::mapFile failed to find out the size of \""
            << file << "\"";
        return;
    }
    if (ibis::zfile::isCompressed(file)) {
        // compressed files can not be mapped, decompress into memory
        doRead(file);
        return;
    }
    if (tmp.st_size > 0) {
        doMap(file, 0, tmp.st_size, 0);
    }
    else {
        LOGGER (ibis::gVerbose > 3)
            << "roFile::mapFile -- file " << file << " exists but is empty";
        return;
    }
    if (m_end >= m_begin + tmp.st_size) {
        // doMap function has finished correctly
        name = ibis::util::strnewdup(file);
    }
    else {
        LOGGER(ibis::gVerbose > 5)
            << "roFile::mapFile(" << file << ") failed on the 1st try, "
            "see if anything can be freed before try again";
        clear();
        ibis::fileManager::instance().unload(0); // free whatever can be freed
        doMap(file, 0, tmp.st_size, 0);

        if (m_end >= m_begin + tmp.st_size) {
            // doMap function has finished correctly on the second try
            name = ibis::util::strnewdup(file);
        }
        else {
            LOGGER(ibis::gVerbose > 1)
                << "Warning -- roFile::mapFile failed twice to map file \""
                << file << "\", will the plain read fair better?";
            clear();
            doRead(file);
            if (m_end >= m_begin + tmp.st_size) {
                name = ibis::util::strnewdup(file);
            }
            else {
                LOGGER(ibis::gVerbose > 1)
                    << "Warning -- roFile::mapFile(" << file
                    << ") did NOT read anything from file either";
                clear();
            }
        }
    }
} // ibis::fileManager::roFile::mapFile

/// Constructor.
ibis::fileManager::rofSegment::rofSegment(const char *fn, off_t b, off_t e)
    : ibis::fileManager::roFile(), filename_(fn), begin_(b), end_(e) {
    if (fn == 0 || *fn == 0 || b >= e)
        return;
    if (ibis::zfile::isCompressed(fn))
        throw ibis::bad_alloc("fileManager::rofSegment::ctor can not map a "
                              "compressed file" IBIS_FILE_LINE);

    doMap(fn, b, e, 0);
    if (m_begin == 0 || m_begin + (e-b) != m_end) {
        // clear the partially filled object and try again
        clear();
        throw ibis::bad_alloc("fileManager::rofSegment::ctor failed to map file"
                              IBIS_FILE_LINE);
    }

    if (m_begin != 0) {
        std::string evt = "fileManager::rofSegment";
        if (ibis::gVerbose > 6) {
            std::ostringstream oss;
            oss << "("  << static_cast<void*>(this) << ", "
                << static_cast<void*>(m_begin) << ", " << fn << ", " << b
                << ", " << e << static_cast<void*>(m_end) << ")";
            evt += oss.str();
        }
        ibis::fileManager::increaseUse(size(), evt.c_str());
    }
    else {
        throw ibis::bad_alloc("fileManager::rofSegment::ctor failed to map file"
                              IBIS_FILE_LINE);
    }
} // ibis::fileManager::rofSegment::rofSegment

void ibis::fileManager::rofSegment::printStatus(std::ostream& out) const {
    if (! filename_.empty()) 
        out << "file name: " << filename_ << "[" << begin_ << ", "
            << end_ << ")\n";
    printBody(out);
} // ibis::fileManager::rofSegment::printStatus
#endif

/// This function maps the specified portion of the file in either
/// read_only (@c opt = 0) mode or read_write (@c opt != 0) mode.
/// @note It assumes the current object contain no valid information.  The
/// caller is responsible to calling function @c clear if necessary.
#if defined(_WIN32) && defined(_MSC_VER)
void ibis::fileManager::roFile::doMap(const char *file, off_t b, off_t e,
                                      int opt) {
    if (file == 0 || *file == 0 || b >= e)
        return; // nothing to do

    if (opt == 0) {
        fdescriptor = CreateFile
            (file, GENERIC_READ, FILE_SHARE_READ,
             NULL, OPEN_EXISTING, FILE_ATTRIBUTE_READONLY, NULL);
    }
    else {
        fdescriptor = CreateFile
            (file, GENERIC_WRITE, FILE_SHARE_READ,
             NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }   
    if (fdescriptor != INVALID_HANDLE_VALUE) {
        DWORD dhi, dlo;
        if (sizeof(off_t) > sizeof(DWORD)) {
            dlo = (e & 0xFFFFFFFF);
            dhi = (e >> 32);
        }
        else {
            dlo = e;
            dhi = 0;
        }
        if (opt == 0) { // create an unnamed file mapping object
            fmap = CreateFileMapping(fdescriptor, NULL, PAGE_READONLY,
                                     dhi, dlo, NULL);
        }
        else {
            fmap = CreateFileMapping(fdescriptor, NULL, PAGE_READWRITE,
                                     dhi, dlo, NULL);
        }
        if (fmap != INVALID_HANDLE_VALUE) {
            DWORD offset = 0;
            if (sizeof(off_t) > sizeof(DWORD)) {
                dlo = (b & 0xFFFFFFFF);
                dhi = (b >> 32);
            }
            else {
                dlo = b;
                dhi = 0;
            }
            if (dlo != 0) { // make sure it matches allocation granularity
                SYSTEM_INFO sysinfo;
                GetSystemInfo(&sysinfo);
                offset = dlo;
                dlo = sysinfo.dwAllocationGranularity *
                    (dlo / sysinfo.dwAllocationGranularity);
                offset -= dlo;
            }
            if (opt == 0) {
                map_begin = MapViewOfFile(fmap, FILE_MAP_READ, dhi, dlo,
                                          e-b+offset);
            }
            else {
                map_begin = MapViewOfFile(fmap, FILE_MAP_WRITE, dhi, dlo,
                                          e-b+offset);
            }
            if (map_begin) {
                mapped  = 1;
                opened  = time(0);
                m_begin = reinterpret_cast<char*>(map_begin) + offset;
                m_end   = m_begin + (e - b);
                std::string evt = "roFile::doMap";
                if (ibis::gVerbose > 6) {
                    std::ostringstream oss;
                    oss << '(' << static_cast<void*>(this) << ", "
                        << static_cast<void*>(m_begin) << ", "
                        << file << ", " << b << ", " << e << ", "
                        << (opt==0?"read-only":"read-write") << ')';
                    evt += oss.str();
                }
                ibis::fileManager::increaseUse(e-b, evt.c_str());
                LOGGER(ibis::gVerbose > 8)
                    << evt << " completed mapping file " << file << " between "
                    << b << " and " << e;
            }
            else {
                if (ibis::gVerbose > 2) {
                    char *lpMsgBuf;
                    FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | 
                                  FORMAT_MESSAGE_FROM_SYSTEM | 
                                  FORMAT_MESSAGE_IGNORE_INSERTS,
                                  NULL, GetLastError(),
                                  MAKELANGID(LANG_NEUTRAL,
                                             SUBLANG_DEFAULT),
                                  (LPTSTR) &lpMsgBuf, 0, NULL);
                    LOGGER(ibis::gVerbose > 2)
                        << "Warning -- " << lpMsgBuf << " " << file;
                    LocalFree(lpMsgBuf);        // Free the buffer.
                }
                m_begin = 0; m_end = 0; mapped = 0;
            }
        }
        else {
            if (ibis::gVerbose > 2) {
                char *lpMsgBuf;
                FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | 
                              FORMAT_MESSAGE_FROM_SYSTEM | 
                              FORMAT_MESSAGE_IGNORE_INSERTS,
                              NULL, GetLastError(),
                              MAKELANGID(LANG_NEUTRAL,
                                         SUBLANG_DEFAULT),
                              (LPTSTR) &lpMsgBuf, 0, NULL);
                LOGGER(ibis::gVerbose > 2)
                    << "Warning -- " << lpMsgBuf << " " << file;
                LocalFree(lpMsgBuf);    // Free the buffer.
            }
            m_begin = 0; m_end = 0; mapped = 0;
        }
    }
    else {
        if (ibis::gVerbose > 2) {
            char *lpMsgBuf;
            FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | 
                          FORMAT_MESSAGE_FROM_SYSTEM | 
                          FORMAT_MESSAGE_IGNORE_INSERTS,
                          NULL, GetLastError(),
                          MAKELANGID(LANG_NEUTRAL,
                                     SUBLANG_DEFAULT),
                          (LPTSTR) &lpMsgBuf, 0, NULL);
            LOGGER(ibis::gVerbose > 2)
                << "Warning -- " << lpMsgBuf << " " << file;
            LocalFree(lpMsgBuf);        // Free the buffer.
        }
        m_begin = 0; m_end = 0; mapped = 0;
    }
} // doMap on WIN32 under MSVC
#elif (HAVE_MMAP+0 > 0)
void ibis::fileManager::roFile::doMap(const char* file, off_t b, off_t e,
                                      int opt) {
    if (file == 0 || *file == 0 || b >= e)
        return;

    if (opt == 0) {
        fdescriptor = open(file, O_RDONLY);
    }
    else {
        fdescriptor = open(file, O_RDWR);
    }
    if (fdescriptor < 0) {
        LOGGER(ibis::gVerbose > 1)
            << "Warning -- roFile::doMap failed to open file \""
            << file << "\" ... "
            << (errno ? strerror(errno) : "no free stdio stream");
        m_begin = 0; m_end = 0; mapped = 0;
        return;
    }

    off_t offset = b;
    // the start of the memory map must be on page boundary
    b = ibis::fileManager::instance().pagesize *
        (b / ibis::fileManager::instance().pagesize);
    offset -= b;
    fsize = e - b;
    if (opt == 0) {
        map_begin = mmap(0, fsize, PROT_READ, MAP_PRIVATE, fdescriptor, b);
    }
    else {
        map_begin = mmap(0, fsize, PROT_READ|PROT_WRITE, MAP_SHARED,
                         fdescriptor, b);
    }
    if (map_begin != MAP_FAILED) {
        mapped  = 1;
        opened  = time(0);
        m_begin = reinterpret_cast<char*>(map_begin) + offset;
        m_end   = reinterpret_cast<char*>(map_begin) + fsize;
        std::string evt = "roFile::doMap";
        if (ibis::gVerbose > 6) {
            std::ostringstream oss;
            oss << '(' << static_cast<void*>(this) << ", "
                << static_cast<void*>(m_begin) << ", "
                << file << ", " << b << ", " << e << ", "
                << (opt==0?"read-only":"read-write") << ')';
            evt += oss.str();
        }
        ibis::fileManager::increaseUse(fsize, evt.c_str());
        LOGGER(ibis::gVerbose > 8)
            << evt << " completed mapping" << file << " between "
            << b << " and " << e;
    }
    else {
        close(fdescriptor);
        LOGGER(ibis::gVerbose > 2)
            << "Warning -- roFile::doMap failed to map file \""
            << file << "\" on file descriptor " << fdescriptor << " ... "
            << strerror(errno);
        m_begin = 0; m_end = 0; mapped = 0;
        fdescriptor = -1;
    }
} // ibis::fileManager::roFile::doMap using mmap
#endif


/////////////////////////////////////////////////////////////////////////////
// ibis::zfile -- zstd compressed data files
/////////////////////////////////////////////////////////////////////////////
#include <zstd.h>
#include <atomic>
#include <vector>

namespace {
const char FBZ_MAGIC[8] = {'#', 'F', 'B', 'Z', 'S', 'T', 'D', '\x01'};
const uint32_t FBZ_VERSION = 1;
const int FBZ_DEFAULT_LEVEL = 3;

/// The initial compression level comes from the environment variable
/// FASTBIT_ZSTD_LEVEL (default 0, i.e., no compression).  Applications
/// such as the WARP storage engine call ibis::zfile::setLevel.
int fbzInitialLevel() {
    const char *str = getenv("FASTBIT_ZSTD_LEVEL");
    if (str == 0 || *str == 0) return 0;
    const int lvl = atoi(str);
    return (lvl < 0 ? 0 : lvl > ZSTD_maxCLevel() ? ZSTD_maxCLevel() : lvl);
}

std::atomic<int> fbz_level(fbzInitialLevel());

/// Per thread compression and decompression contexts.
struct fbzContexts {
    ZSTD_CCtx *cctx;
    ZSTD_DCtx *dctx;
    fbzContexts() : cctx(0), dctx(0) {}
    ~fbzContexts() {
        if (cctx) ZSTD_freeCCtx(cctx);
        if (dctx) ZSTD_freeDCtx(dctx);
    }
    ZSTD_CCtx *c() {if (cctx == 0) cctx = ZSTD_createCCtx(); return cctx;}
    ZSTD_DCtx *d() {if (dctx == 0) dctx = ZSTD_createDCtx(); return dctx;}
};
thread_local fbzContexts fbz_ctx;

int64_t fbzPread(int fdes, void* buf, uint64_t n, uint64_t off) {
    uint64_t done = 0;
    while (done < n) {
        ssize_t r = ::pread(fdes, static_cast<char*>(buf)+done, n-done,
                            off+done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        done += r;
    }
    return done;
}

int64_t fbzPwrite(int fdes, const void* buf, uint64_t n, uint64_t off) {
    uint64_t done = 0;
    while (done < n) {
        ssize_t r = ::pwrite(fdes, static_cast<const char*>(buf)+done,
                             n-done, off+done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += r;
    }
    return done;
}

void fbzInitHeader(ibis::zfile::header& hdr, uint32_t elem) {
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, FBZ_MAGIC, sizeof(FBZ_MAGIC));
    hdr.version = FBZ_VERSION;
    hdr.elem_size = elem;
}

/// Compress n bytes into frames of at most FRAME_SIZE logical bytes and
/// append them to out.  Returns the number of frames or < 0 on error.
int fbzCompress(const char* src, size_t n, int lvl, std::string& out) {
    ZSTD_CCtx *cctx = fbz_ctx.c();
    if (cctx == 0) return -1;
    int nframes = 0;
    for (size_t off = 0; off < n; off += ibis::zfile::FRAME_SIZE) {
        const size_t len = (n - off < ibis::zfile::FRAME_SIZE ?
                            n - off : ibis::zfile::FRAME_SIZE);
        const size_t bound = ZSTD_compressBound(len);
        const size_t old = out.size();
        out.resize(old + bound);
        /* the frames have a checksum of their content: after a crash of
           the system the frames that were not written completely are found
           (see zfile::recover) */
        ZSTD_CCtx_reset(cctx, ZSTD_reset_session_and_parameters);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, lvl);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1);
        const size_t csz = ZSTD_compress2(cctx, &out[old], bound,
                                          src + off, len);
        if (ZSTD_isError(csz)) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- zfile failed to compress " << len
                << " bytes ... " << ZSTD_getErrorName(csz);
            out.resize(old);
            return -2;
        }
        out.resize(old + csz);
        ++ nframes;
    }
    return nframes;
}

static_assert(sizeof(ibis::zfile::header) == ibis::zfile::HEADER_SIZE,
              "the header of a compressed file has 64 bytes");

/* the appends of the thread are synced (see zfile::setSyncAppends): a
   thread that writes rows which may be lost by a crash says so for its
   writes only, the other writers (a rewrite of a partition, a copy of a
   table) sync theirs */
thread_local bool fbz_sync_appends = true;

/* The content of a file without durable fields was synced before its header
   was written (the files written before the fields existed): all of it is
   durable */
void fbzKeepDurable(ibis::zfile::header& hdr) {
    if (hdr.durable_magic != ibis::zfile::DURABLE_MAGIC) {
        hdr.durable_comp = hdr.comp_size;
        hdr.durable_raw = hdr.raw_size;
        hdr.durable_frames = hdr.nframes;
        hdr.durable_magic = ibis::zfile::DURABLE_MAGIC;
    }
}

/* all the frames of the header are on disk */
void fbzMarkDurable(ibis::zfile::header& hdr) {
    hdr.durable_comp = hdr.comp_size;
    hdr.durable_raw = hdr.raw_size;
    hdr.durable_frames = hdr.nframes;
    hdr.durable_magic = ibis::zfile::DURABLE_MAGIC;
}

int fbzEffectiveLevel() {
    int lvl = fbz_level.load();
    return (lvl > 0 ? lvl : FBZ_DEFAULT_LEVEL);
}
} // anonymous namespace

int ibis::zfile::level() {
    return fbz_level.load();
}

void ibis::zfile::setLevel(int lvl) {
    if (lvl < 0) lvl = 0;
    if (lvl > ZSTD_maxCLevel()) lvl = ZSTD_maxCLevel();
    fbz_level.store(lvl);
}

int ibis::zfile::readHeader(int fdes, ibis::zfile::header& hdr) {
    if (fdes < 0) return -1;
    const int64_t n = fbzPread(fdes, &hdr, sizeof(hdr), 0);
    if (n < 0) return -2;
    if (n < (int64_t)sizeof(hdr) ||
        memcmp(hdr.magic, FBZ_MAGIC, sizeof(FBZ_MAGIC)) != 0)
        return 1;
    if (hdr.version != FBZ_VERSION) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile found unsupported version " << hdr.version;
        return -3;
    }
    return 0;
}

bool ibis::zfile::isCompressed(int fdes) {
    ibis::zfile::header hdr;
    return (readHeader(fdes, hdr) == 0);
}

bool ibis::zfile::isCompressed(const char* fname) {
    if (fname == 0 || *fname == 0) return false;
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return false;
    const bool ret = isCompressed(fdes);
    UnixClose(fdes);
    return ret;
}

bool ibis::zfile::shouldCompress(int fdes) {
    Stat_T st;
    if (fstat(fdes, &st) != 0) return false;
    if (st.st_size == 0) return (level() > 0);
    return isCompressed(fdes);
}

bool ibis::zfile::shouldCompress(const char* fname) {
    if (fname == 0 || *fname == 0) return false;
    Stat_T st;
    if (UnixStat(fname, &st) != 0 || st.st_size == 0)
        return (level() > 0);
    return isCompressed(fname);
}

int64_t ibis::zfile::logicalSize(int fdes) {
    ibis::zfile::header hdr;
    const int ierr = readHeader(fdes, hdr);
    if (ierr == 0) return hdr.raw_size;
    if (ierr < 0) return -1;
    Stat_T st;
    if (fstat(fdes, &st) != 0) return -1;
    return st.st_size;
}

int64_t ibis::zfile::logicalSize(const char* fname) {
    if (fname == 0 || *fname == 0) return -1;
    Stat_T st;
    if (UnixStat(fname, &st) != 0) return -1;
    if ((size_t)st.st_size < HEADER_SIZE) return st.st_size;
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return -1;
    const int64_t ret = logicalSize(fdes);
    UnixClose(fdes);
    return ret;
}

int64_t ibis::zfile::readRange(int fdes, uint64_t begin, uint64_t end,
                               void* dst) {
    ibis::zfile::header hdr;
    int ierr = readHeader(fdes, hdr);
    if (ierr != 0) {
        if (ierr > 0) { // plain file
            return fbzPread(fdes, dst, end > begin ? end-begin : 0, begin);
        }
        return ierr;
    }
    if (end > hdr.raw_size) end = hdr.raw_size;
    if (begin >= end) return 0;

    std::string comp;
    comp.resize(hdr.comp_size);
    if (fbzPread(fdes, &comp[0], hdr.comp_size, HEADER_SIZE)
        != (int64_t)hdr.comp_size) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::readRange failed to read "
            << hdr.comp_size << " compressed bytes";
        return -4;
    }

    ZSTD_DCtx *dctx = fbz_ctx.d();
    if (dctx == 0) return -5;
    char *out = static_cast<char*>(dst);
    std::vector<char> tmp;
    uint64_t lpos = 0; // logical position of the current frame
    size_t cpos = 0;   // position of the current frame in comp
    while (cpos < comp.size() && lpos < end) {
        const size_t fcsz =
            ZSTD_findFrameCompressedSize(comp.data()+cpos, comp.size()-cpos);
        const unsigned long long flsz =
            ZSTD_getFrameContentSize(comp.data()+cpos, comp.size()-cpos);
        if (ZSTD_isError(fcsz) || flsz == ZSTD_CONTENTSIZE_ERROR ||
            flsz == ZSTD_CONTENTSIZE_UNKNOWN) {
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- zfile::readRange found a corrupt frame at "
                << cpos;
            return -6;
        }
        if (lpos + flsz > begin) {
            const uint64_t b = (begin > lpos ? begin - lpos : 0);
            const uint64_t e = (end < lpos + flsz ? end - lpos : flsz);
            char *target;
            if (b == 0 && e == flsz) { // whole frame wanted
                target = out + (lpos - begin);
            }
            else {
                tmp.resize(flsz);
                target = tmp.data();
            }
            const size_t dsz = ZSTD_decompressDCtx(dctx, target, flsz,
                                                   comp.data()+cpos, fcsz);
            if (ZSTD_isError(dsz) || dsz != flsz) {
                LOGGER(ibis::gVerbose >= 0)
                    << "Warning -- zfile::readRange failed to decompress "
                    "frame at " << cpos << " ... "
                    << (ZSTD_isError(dsz) ? ZSTD_getErrorName(dsz) : "short");
                return -7;
            }
            if (target != out + (lpos - begin)) {
                memcpy(out + (lpos + b - begin), target + b, e - b);
            }
        }
        lpos += flsz;
        cpos += fcsz;
    }
    return end - begin;
}

int64_t ibis::zfile::readRange(const char* fname, uint64_t begin,
                               uint64_t end, void* dst) {
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return -1;
    const int64_t ret = readRange(fdes, begin, end, dst);
    UnixClose(fdes);
    return ret;
}

int ibis::zfile::openRead(const char* fname) {
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return fdes;
    ibis::zfile::header hdr;
    if (readHeader(fdes, hdr) != 0)
        return fdes; // plain file (errors are left to the caller)

    // Decompress into an anonymous in-memory file so that the caller can
    // seek and read as if it were the plain data file.
    int mfd = -1;
#if defined(__linux__)
    mfd = memfd_create("fastbit-zfile", MFD_CLOEXEC);
#endif
    if (mfd < 0) {
        FILE *tf = tmpfile();
        if (tf != 0) {
            mfd = dup(fileno(tf));
            fclose(tf);
        }
    }
    if (mfd < 0) {
        UnixClose(fdes);
        return -1;
    }
    int ierr = 0;
    if (hdr.raw_size > 0) {
        if (ftruncate(mfd, hdr.raw_size) != 0) {
            ierr = -2;
        }
        else {
            void *addr = mmap(0, hdr.raw_size, PROT_READ|PROT_WRITE,
                              MAP_SHARED, mfd, 0);
            if (addr == MAP_FAILED) {
                ierr = -3;
            }
            else {
                if (readRange(fdes, 0, hdr.raw_size, addr)
                    != (int64_t)hdr.raw_size)
                    ierr = -4;
                munmap(addr, hdr.raw_size);
            }
        }
    }
    UnixClose(fdes);
    if (ierr != 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::openRead(" << fname
            << ") failed to decompress the file, error " << ierr;
        UnixClose(mfd);
        return -1;
    }
    (void) UnixSeek(mfd, 0, SEEK_SET);
    return mfd;
}

FILE* ibis::zfile::fopenRead(const char* fname) {
    int fdes = openRead(fname);
    if (fdes < 0) return 0;
    FILE *fptr = fdopen(fdes, "rb");
    if (fptr == 0) UnixClose(fdes);
    return fptr;
}

int ibis::zfile::readAll(const char* fname, std::string& out) {
    out.clear();
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return -1;
    IBIS_BLOCK_GUARD(UnixClose, fdes);
    const int64_t sz = logicalSize(fdes);
    if (sz < 0) return -2;
    if (sz == 0) return 0;
    out.resize(sz);
    if (readRange(fdes, 0, sz, &out[0]) != sz) {
        out.clear();
        return -3;
    }
    return 0;
}

int ibis::zfile::append(const char* fname, const void* buf, size_t n,
                        uint32_t elem) {
    if (fname == 0 || *fname == 0) return -1;
    int fdes = UnixOpen(fname, O_RDWR | O_CREAT, 0666);
    if (fdes < 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::append failed to open " << fname
            << " ... " << strerror(errno);
        return -2;
    }
    IBIS_BLOCK_GUARD(UnixClose, fdes);
    return append(fdes, buf, n, elem);
}

namespace {
    // an append whose frames are written and whose header is not
    struct DeferredAppend {
        int fd;                    // a copy of the descriptor, owned here
        ibis::zfile::header hdr;   // the header to write when the frames are on disk
        dev_t dev;
        ino_t ino;
    };
    struct DeferState {
        int depth = 0;
        std::vector<DeferredAppend> pending;
    };
    thread_local DeferState gDefer;
}

ibis::zfile::deferSync::deferSync() {
    ++ gDefer.depth;
}

ibis::zfile::deferSync::~deferSync() {
    if (-- gDefer.depth == 0)
        (void) ibis::zfile::commitDeferred();
}

int ibis::zfile::commitDeferred() {
    std::vector<DeferredAppend> pending;
    pending.swap(gDefer.pending);
    if (pending.empty()) return 0;
    std::vector<int> failed(pending.size(), 0);
    // One after the other: a thread for each file (the files are synced
    // together to let the disk work on all of them) costs more than it
    // saves.  The writers that sync at the same time share the journal
    // commits of the file system, and creating and joining the threads of
    // every write was a large part of the time of a statement.
    for (size_t i = 0; i < pending.size(); ++ i) {
        failed[i] = (fdatasync(pending[i].fd) != 0);
    }
    int nfail = 0;
    for (size_t i = 0; i < pending.size(); ++ i) {
        // the header refers to frames that are on disk now
        if (failed[i] == 0) fbzMarkDurable(pending[i].hdr);
        if (failed[i] == 0 &&
            fbzPwrite(pending[i].fd, &(pending[i].hdr), sizeof(pending[i].hdr), 0)
            == (int64_t)sizeof(pending[i].hdr)) {
            // done
        }
        else {
            ++ nfail;
            LOGGER(ibis::gVerbose >= 0)
                << "Warning -- zfile::commitDeferred failed to make an "
                "appended file durable";
        }
        UnixClose(pending[i].fd);
    }
    return nfail;
}

int ibis::zfile::append(int fdes, const void* buf, size_t n, uint32_t elem) {
    ibis::zfile::header hdr;
    Stat_T st;
    if (fstat(fdes, &st) != 0) return -3;
    // The header of a file that has an append waiting is not up to date:
    // the append is completed first.
    if (gDefer.depth > 0) {
        for (const auto &d : gDefer.pending) {
            if (d.dev == st.st_dev && d.ino == st.st_ino) {
                (void) commitDeferred();
                break;
            }
        }
    }
    if (st.st_size == 0) {
        fbzInitHeader(hdr, elem);
    }
    else if (readHeader(fdes, hdr) != 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::append can not append to file descriptor "
            << fdes << " because it is not a compressed data file";
        return -4;
    }
    fbzKeepDurable(hdr);
    if (n == 0 && st.st_size != 0) return 0;

    std::string comp;
    const int nf = fbzCompress(static_cast<const char*>(buf), n,
                               fbzEffectiveLevel(), comp);
    if (nf < 0) return -5;

    // Bytes beyond the frames recorded in the header are left over from an
    // incomplete append and are overwritten.
    const uint64_t pos = HEADER_SIZE + hdr.comp_size;
    if (!comp.empty() &&
        fbzPwrite(fdes, comp.data(), comp.size(), pos) != (int64_t)comp.size())
        return -6;
    if ((uint64_t)st.st_size > pos + comp.size()) {
        if (ftruncate(fdes, pos + comp.size()) != 0) return -7;
    }
    if (!fbz_sync_appends && !comp.empty()) {
        // the frames are not synced: the header refers to them at once, its
        // durable fields stay the ones of the frames that are on disk (see
        // makeDurable and recover)
        hdr.raw_size += n;
        hdr.comp_size += comp.size();
        hdr.nframes += nf;
        if (fbzPwrite(fdes, &hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr))
            return -9;
        return 0;
    }
    if (gDefer.depth > 0 && !comp.empty()) {
        // the frames are synced with the ones of the other files, the header
        // is written then
        const int copy = dup(fdes);
        if (copy >= 0) {
            hdr.raw_size += n;
            hdr.comp_size += comp.size();
            hdr.nframes += nf;
            DeferredAppend d;
            d.fd = copy;
            d.hdr = hdr;
            d.dev = st.st_dev;
            d.ino = st.st_ino;
            gDefer.pending.push_back(d);
            return 0;
        }
    }
    // make sure the frames are on disk before the header refers to them
    if (!comp.empty() && fdatasync(fdes) != 0) return -8;
    hdr.raw_size += n;
    hdr.comp_size += comp.size();
    hdr.nframes += nf;
    fbzMarkDurable(hdr);
    if (fbzPwrite(fdes, &hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr))
        return -9;
    return 0;
}

void ibis::zfile::setSyncAppends(bool sync) {
    fbz_sync_appends = sync;
}

bool ibis::zfile::syncAppends() {
    return fbz_sync_appends;
}

int ibis::zfile::makeDurable(const char* fname) {
    int fdes = UnixOpen(fname, O_RDWR);
    if (fdes < 0) return (errno == ENOENT ? 0 : -1);
    IBIS_BLOCK_GUARD(UnixClose, fdes);
    if (fdatasync(fdes) != 0) return -2;
    ibis::zfile::header hdr;
    if (readHeader(fdes, hdr) != 0) return 0; // a plain file
    if (hdr.durable_magic == DURABLE_MAGIC &&
        hdr.durable_comp == hdr.comp_size)
        return 0;
    fbzMarkDurable(hdr);
    if (fbzPwrite(fdes, &hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr))
        return -3;
    if (fdatasync(fdes) != 0) return -4;
    return 0;
}

int64_t ibis::zfile::recover(const char* fname) {
    int fdes = UnixOpen(fname, O_RDWR);
    if (fdes < 0) return -1;
    IBIS_BLOCK_GUARD(UnixClose, fdes);
    Stat_T st;
    if (fstat(fdes, &st) != 0) return -2;
    ibis::zfile::header hdr;
    const int ierr = readHeader(fdes, hdr);
    if (ierr > 0) return st.st_size; // a plain file
    if (ierr < 0) return -3;
    // the frames that are on disk, then the ones after them that are valid
    uint64_t comp = hdr.comp_size, raw = hdr.raw_size;
    uint32_t frames = hdr.nframes;
    if (hdr.durable_magic == DURABLE_MAGIC) {
        comp = hdr.durable_comp;
        raw = hdr.durable_raw;
        frames = hdr.durable_frames;
    }
    const uint64_t end = (uint64_t)st.st_size;
    if (HEADER_SIZE + comp > end) {
        // the durable frames are not all there, the file can not be read
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::recover finds " << fname
            << " shorter than its durable content";
        return -4;
    }
    std::string rest(end - HEADER_SIZE - comp, '\0');
    if (!rest.empty() &&
        fbzPread(fdes, &rest[0], rest.size(), HEADER_SIZE + comp)
        != (int64_t)rest.size())
        return -5;
    ZSTD_DCtx *dctx = fbz_ctx.d();
    if (dctx == 0) return -6;
    std::vector<char> tmp;
    size_t cpos = 0;
    while (cpos < rest.size()) {
        const size_t fcsz =
            ZSTD_findFrameCompressedSize(rest.data()+cpos, rest.size()-cpos);
        const unsigned long long flsz =
            ZSTD_getFrameContentSize(rest.data()+cpos, rest.size()-cpos);
        if (ZSTD_isError(fcsz) || flsz == ZSTD_CONTENTSIZE_ERROR ||
            flsz == ZSTD_CONTENTSIZE_UNKNOWN || flsz > FRAME_SIZE)
            break;
        tmp.resize(flsz);
        const size_t dsz = ZSTD_decompressDCtx(dctx, tmp.data(), flsz,
                                               rest.data()+cpos, fcsz);
        if (ZSTD_isError(dsz) || dsz != flsz)
            break; // not written completely: its checksum does not match
        cpos += fcsz;
        comp += fcsz;
        raw += flsz;
        ++ frames;
    }
    if (hdr.comp_size != comp || hdr.raw_size != raw ||
        hdr.nframes != frames || end != HEADER_SIZE + comp ||
        hdr.durable_magic != DURABLE_MAGIC || hdr.durable_comp != comp) {
        hdr.comp_size = comp;
        hdr.raw_size = raw;
        hdr.nframes = frames;
        fbzMarkDurable(hdr);
        if (ftruncate(fdes, HEADER_SIZE + comp) != 0) return -7;
        if (fbzPwrite(fdes, &hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr))
            return -8;
        if (fdatasync(fdes) != 0) return -9;
    }
    return raw;
}

int ibis::zfile::truncateLogical(const char* fname, uint64_t size) {
    const int64_t lsz = logicalSize(fname);
    if (lsz < 0) return -1;
    if ((uint64_t)lsz <= size) return 0;
    if (! isCompressed(fname)) {
        if (truncate(fname, size) != 0) return -2;
        int fdes = UnixOpen(fname, O_RDWR);
        if (fdes >= 0) {
            (void) fdatasync(fdes);
            UnixClose(fdes);
        }
        return 0;
    }
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return -3;
    ibis::zfile::header hdr;
    const int ierr = readHeader(fdes, hdr);
    std::vector<char> buf(size);
    const int64_t got = (ierr == 0 ? readRange(fdes, 0, size, buf.data()) : -4);
    UnixClose(fdes);
    if (got != (int64_t)size) return -5;
    return writeWhole(fname, buf.data(), size, hdr.elem_size, true);
}

int ibis::zfile::writeWhole(const char* fname, const void* buf, size_t n,
                            uint32_t elem, bool compress) {
    if (fname == 0 || *fname == 0) return -1;
    std::string tmpname = fname;
    tmpname += ".fbztmp";
    int fdes = UnixOpen(tmpname.c_str(), OPEN_WRITENEW, 0666);
    if (fdes < 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::writeWhole failed to open " << tmpname
            << " ... " << strerror(errno);
        return -2;
    }
    int ierr = 0;
    if (compress) {
        ibis::zfile::header hdr;
        fbzInitHeader(hdr, elem);
        std::string comp;
        const int nf = fbzCompress(static_cast<const char*>(buf), n,
                                   fbzEffectiveLevel(), comp);
        if (nf < 0) {
            ierr = -3;
        }
        else {
            hdr.raw_size = n;
            hdr.comp_size = comp.size();
            hdr.nframes = nf;
            if (fbzPwrite(fdes, &hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr)
                || fbzPwrite(fdes, comp.data(), comp.size(), HEADER_SIZE)
                != (int64_t)comp.size())
                ierr = -4;
        }
    }
    else if (n > 0 && fbzPwrite(fdes, buf, n, 0) != (int64_t)n) {
        ierr = -4;
    }
    if (ierr == 0 && fdatasync(fdes) != 0) ierr = -5;
    UnixClose(fdes);
    if (ierr == 0 && rename(tmpname.c_str(), fname) != 0) ierr = -6;
    if (ierr != 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::writeWhole(" << fname
            << ") failed with error code " << ierr;
        (void) remove(tmpname.c_str());
    }
    return ierr;
}

int ibis::zfile::resize(const char* fname, uint64_t newsize, uint32_t elem,
                        const void* fill) {
    const int64_t oldsize = logicalSize(fname);
    if (oldsize < 0) return -1;
    if ((uint64_t)oldsize == newsize) return 0;
    if ((uint64_t)oldsize < newsize) { // pad at the end
        std::string pad(newsize - oldsize, '\0');
        if (fill != 0 && elem > 0) {
            for (size_t i = 0; i < pad.size(); ++ i)
                pad[i] = static_cast<const char*>(fill)[(oldsize+i) % elem];
        }
        return append(fname, pad.data(), pad.size(), elem);
    }
    std::string content;
    if (readAll(fname, content) != 0) return -2;
    content.resize(newsize);
    return writeWhole(fname, content.data(), content.size(), elem, true);
}

int ibis::zfile::resize(int fdes, uint64_t newsize, uint32_t elem,
                        const void* fill) {
    ibis::zfile::header hdr;
    if (readHeader(fdes, hdr) != 0) return -1;
    if (hdr.raw_size == newsize) return 0;
    if (hdr.raw_size < newsize) { // pad at the end
        std::string pad(newsize - hdr.raw_size, '\0');
        if (fill != 0 && elem > 0) {
            for (size_t i = 0; i < pad.size(); ++ i)
                pad[i] = static_cast<const char*>(fill)
                    [(hdr.raw_size+i) % elem];
        }
        return append(fdes, pad.data(), pad.size(), elem);
    }
    // truncate: decompress what is kept and rewrite the file in place
    std::string content;
    content.resize(newsize);
    if (newsize > 0 &&
        readRange(fdes, 0, newsize, &content[0]) != (int64_t)newsize)
        return -2;
    std::string comp;
    const int nf = fbzCompress(content.data(), content.size(),
                               fbzEffectiveLevel(), comp);
    if (nf < 0) return -3;
    hdr.raw_size = newsize;
    hdr.comp_size = comp.size();
    hdr.nframes = nf;
    if (fbzPwrite(fdes, comp.data(), comp.size(), HEADER_SIZE)
        != (int64_t)comp.size() ||
        ftruncate(fdes, HEADER_SIZE + comp.size()) != 0 ||
        fdatasync(fdes) != 0 ||
        fbzPwrite(fdes, &hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr))
        return -4;
    return 0;
}

int ibis::zfile::compact(const char* fname) {
    int fdes = UnixOpen(fname, OPEN_READONLY);
    if (fdes < 0) return -1;
    ibis::zfile::header hdr;
    const int ierr = readHeader(fdes, hdr);
    UnixClose(fdes);
    if (ierr < 0) return -2;
    uint32_t elem = 0;
    if (ierr == 0) {
        // already compressed with full size frames
        if (hdr.nframes <= (hdr.raw_size + FRAME_SIZE - 1) / FRAME_SIZE)
            return 1;
        elem = hdr.elem_size;
    }
    std::string content;
    if (readAll(fname, content) != 0) return -3;
    if (content.empty()) return 1;
    return writeWhole(fname, content.data(), content.size(), elem, true);
}

ibis::zfile::plainScope::plainScope(const char* fname)
    : name_(fname != 0 ? fname : ""), recompress_(false) {
    if (name_.empty()) return;
    Stat_T st;
    if (UnixStat(name_.c_str(), &st) != 0 || st.st_size == 0) {
        recompress_ = (level() > 0);
        return;
    }
    if (! isCompressed(name_.c_str())) return;
    std::string content;
    if (readAll(name_.c_str(), content) != 0 ||
        writeWhole(name_.c_str(), content.data(), content.size(), 0, false)
        != 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::plainScope failed to decompress "
            << name_;
        return;
    }
    recompress_ = true;
}

ibis::zfile::plainScope::~plainScope() {
    if (! recompress_) return;
    Stat_T st;
    if (UnixStat(name_.c_str(), &st) != 0 || st.st_size == 0) return;
    if (compact(name_.c_str()) < 0) {
        LOGGER(ibis::gVerbose >= 0)
            << "Warning -- zfile::plainScope failed to compress " << name_;
    }
}
