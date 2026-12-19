// IBonDriver / IBonDriver2 interface declarations (BonDriver specification).
#pragma once
#include <windows.h>

class IBonDriver
{
public:
    virtual ~IBonDriver() {}
    virtual const BOOL OpenTuner() = 0;
    virtual void CloseTuner() = 0;
    virtual const BOOL SetChannel(const BYTE bCh) = 0;
    virtual const float GetSignalLevel() = 0;
    virtual const DWORD WaitTsStream(const DWORD dwTimeOut = 0) = 0;
    virtual const DWORD GetReadyCount() = 0;
    virtual const BOOL GetTsStream(BYTE *pDst, DWORD *pdwSize, DWORD *pdwRemain) = 0;
    virtual const BOOL GetTsStream(BYTE **ppDst, DWORD *pdwSize, DWORD *pdwRemain) = 0;
    virtual void PurgeTsStream() = 0;
    virtual void Release() = 0;
};

class IBonDriver2 : public IBonDriver
{
public:
    virtual LPCTSTR GetTunerName() = 0;
    virtual const BOOL IsTunerOpening() = 0;
    virtual LPCTSTR EnumTuningSpace(const DWORD dwSpace) = 0;
    virtual LPCTSTR EnumChannelName(const DWORD dwSpace, const DWORD dwChannel) = 0;
    virtual const BOOL SetChannel(const DWORD dwSpace, const DWORD dwChannel) = 0;
    virtual const DWORD GetCurSpace() = 0;
    virtual const DWORD GetCurChannel() = 0;
};
