/* ------------------------------------------------------------- */
/* Program . . . : ILEastic - main interface                     */
/* Date  . . . . : 02.06.2018                                    */
/* Design  . . . : Niels Liisberg                                */
/* Function  . . : Main Socket server                            */
/*                                                               */
/* By     Date       PTF     Description                         */
/* NL     02.06.2018         New program                         */
/* ------------------------------------------------------------- */
#define _MULTI_THREADED

// max number of concurrent threads
#define FD_SETSIZE 4096
#define MAXHEADERS 4096
#define MAX_HEADER_WAIT 120
#define MAX_PAYLOAD_WAIT 120

#include "os2.h"
#include <pthread.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
//#include <decimal.h>
#include <fcntl.h>
#include <time.h>       /* time_t, struct tm, time, localtime, strftime */
#include <regex.h>


/* in qsysinc library */
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <gskssl.h>
#include <ssl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <errno.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/signal.h>


#include "ostypes.h"
#include "teramem.h"
#include "varchar.h"
#include "streamer.h"
#include "sysdef.h"
#include "sndpgmmsg.h"
#include "strUtil.h"
#include "e2aa2e.h"
#include "xlate.h"
#include "xlate.h"
#include "simpleList.h"
#include "parms.h"
#include "fcgi_stdio.h"
#include "jsonxml.h"


// callback function pointers
BOOL (*receiveHeader)  (PREQUEST pRequest);
BOOL shutdownFlag = false;

BOOL isSecure(PCONFIG config);

/* The mTLS fields came out of the config's filler (2026-05): programs compiled with the header
   before them have blanks (x'40') there, so only the documented values count - anything else
   is "no client certificate". */
static CLIENT_AUTH_MODE clientAuthMode(PCONFIG config)
{
    return (config->clientAuthMode == CLIENT_AUTH_MODE_REQUIRED
        ||  config->clientAuthMode == CLIENT_AUTH_MODE_PASSTHRU) ? config->clientAuthMode : CLIENT_AUTH_MODE_NONE;
}
static BOOL tlsClientCertEnabled(PCONFIG config)
{
    return config->tlsClientCertEnabled == 1;
}
void log_gskit_error(const char * msg, int rc);
int setupGskitEnvironment(PCONFIG pConfig);
int setupSecureSocket(PCONFIG pConfig, int clientSocket);
void addCertificateDetails(gsk_handle * sslHandle, void * tlsCertNode, GSK_CERT_ID certificateType);
void addClientCertificateValidationResult(gsk_handle * sslHandle, void * tlsCertNode);

VARCHAR256 il_getCallingProgramPath();

/* --------------------------------------------------------------------------- */
void prepareResponse (PRESPONSE pResponse)
{
    // if not put yet
    if (pResponse->firstWrite) {
        putHeader (pResponse); 
        pResponse->firstWrite = false;
    }
}
/* --------------------------------------------------------------------------- */
// end of chunks
void putChunkEnd (PRESPONSE pResponse)
{
    int     rc;
    int     bytesSent = 0;
    LONG    lenleni;
    UCHAR   lenbuf [32];

    if (pResponse->pConfig->protocol == PROT_FASTCGI
    ||  pResponse->pConfig->protocol == PROT_SECFASTCGI) {
        return;
    }

    prepareResponse  (pResponse);

    lenleni = sprintf (lenbuf , "0\r\n\r\n" );  // end of chunks
    meme2a(lenbuf,lenbuf, lenleni);

    if (isSecure(pResponse->pConfig)) {
        rc = gsk_secure_soc_write(pResponse->pConfig->sessionHandle, lenbuf, lenleni, &bytesSent);
        if (rc != GSK_OK) {
            il_joblog("Error on writing chunk end to socket. GSKit error code: %d", rc);
        }
    }
    else {
        rc = write(pResponse->pConfig->clientSocket, lenbuf, lenleni);
    }
}
/* --------------------------------------------------------------------------- */
void putChunk (PRESPONSE pResponse, PUCHAR buf, LONG len)
{
    int rc;
    int bytesSent = 0;
    LONG   lenleni;
    PUCHAR tempBuf;
    PUCHAR wrkBuf;

    if (len == 0) {
        return;
    }

    tempBuf = memAlloc ( len + 16);
    wrkBuf = tempBuf;

    prepareResponse  (pResponse);

    if (pResponse->pConfig->protocol == PROT_FASTCGI
    ||  pResponse->pConfig->protocol == PROT_SECFASTCGI) {
        rc = FCGX_PutStr( buf , len , pResponse->pConfig->fcgi.out);
        memFree (&tempBuf);
        return;
    }

    lenleni = sprintf (wrkBuf , "%x\r\n" , len);
    meme2a( wrkBuf , wrkBuf , lenleni);
    wrkBuf += lenleni;

    memcpy (wrkBuf , buf, len);
    wrkBuf += len;

    *(wrkBuf++) =  0x0d;
    *(wrkBuf++) =  0x0a;

    if (isSecure(pResponse->pConfig)) {
        rc = gsk_secure_soc_write(pResponse->pConfig->sessionHandle, tempBuf, wrkBuf - tempBuf, &bytesSent);
        if (rc != GSK_OK) {
            il_joblog("Error on writing chunk to socket. GSKit error code: %d", rc);
        }
    }
    else {
        rc = write(pResponse->pConfig->clientSocket, tempBuf , wrkBuf - tempBuf);
    }

    memFree (&tempBuf);

}
/* --------------------------------------------------------------------------- */
void putChunkXlate (PRESPONSE pResponse, PUCHAR buf, LONG len)
{
    int rc;
    int bytesSent = 0;
    LONG lenleni;
    int outlen = len * 4;
    UCHAR lenBuf [16];
    PUCHAR tempBuf;
    PUCHAR wrkBuf;
    PUCHAR totBuf;
    PUCHAR input;
    size_t inbytesleft, outbytesleft, totalWriteLen ;

    if (len == 0) {
        return;
    }

    prepareResponse  (pResponse);

    input = buf;
    inbytesleft = len;
    outbytesleft = outlen;
    totBuf = memAlloc ( 16 + (outlen));     // The Chunk header + the max size which twice the byte size
    wrkBuf = tempBuf = totBuf + 16;       // Make room for the chunk header ( max 16 bytes)

    rc = iconv ( pResponse->pConfig->e2a->Iconv , &input , &inbytesleft, &wrkBuf , &outbytesleft);

    totalWriteLen = wrkBuf - tempBuf;

    if (pResponse->pConfig->protocol == PROT_FASTCGI || pResponse->pConfig->protocol == PROT_SECFASTCGI) {
        rc = FCGX_PutStr( tempBuf , totalWriteLen , pResponse->pConfig->fcgi.out);
        memFree (&totBuf);
        return;
    }

    // Build the Chunk header
    lenleni = sprintf (lenBuf , "%x\r\n" , totalWriteLen);
    tempBuf -= lenleni;
    meme2a( tempBuf , lenBuf  , lenleni);

    *(wrkBuf++) =  0x0d;
    *(wrkBuf++) =  0x0a;
    totalWriteLen = wrkBuf - tempBuf;

    if (isSecure(pResponse->pConfig)) {
        rc = gsk_secure_soc_write(pResponse->pConfig->sessionHandle, tempBuf, totalWriteLen, &bytesSent);
        if (rc != GSK_OK) {
            il_joblog("Error on writing chunk (xlate) to socket. GSKit error code: %d", rc);
        }
    }
    else {
        rc = write(pResponse->pConfig->clientSocket, tempBuf , totalWriteLen);
    }

    memFree (&totBuf);
}
/* --------------------------------------------------------------------------- */
/*  Sun, 06 Nov 1994 08:49:37 GMT    ; IMF-fixdate */
/* --------------------------------------------------------------------------- */
PUCHAR imfTimeString(PUCHAR buf)
{
    time_t rawtime;
    struct tm timeinfo;
    static const UCHAR * dayname   [] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    static const UCHAR * monthname [] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov","Dec"};

    time (&rawtime);
    gmtime_r (&rawtime , &timeinfo);

    sprintf(
        buf,"%s, %02d %s %4d %02d:%02d:%02d GMT",
        dayname[timeinfo.tm_wday],
        timeinfo.tm_mday,
        monthname[timeinfo.tm_mon],
        timeinfo.tm_year + 1900,
        timeinfo.tm_hour,
        timeinfo.tm_min,
        timeinfo.tm_sec
    );
    return buf;
}
/* --------------------------------------------------------------------------- */
void putHeader (PRESPONSE pResponse)
{
    const int HEADER_SIZE = 4096;

    size_t rc;
    int bytesSent = 0;
    UCHAR  header [HEADER_SIZE];
    PUCHAR p = header;
    LONG len;
    LONG newLen;
    LONG hdrLen;
    UCHAR timeBuffer [128];
    SLISTITERATOR headers;
    PSLISTNODE pNode;


    p += sprintf(p ,
        "HTTP/1.1 %d %s\r\n"
        "Date: %s\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-type: %s;charset=%s\r\n",
        pResponse->status,
        vc2str(&pResponse->statusText),
        imfTimeString(timeBuffer),
        vc2str(&pResponse->contentType),
        vc2str(&pResponse->charset)
    );

    headers = sList_setIterator(pResponse->headerList);
    while (sList_foreach (&headers) == ON) {
        pNode = headers.this;
        hdrLen = strlen(pNode->payloadData) + 4; // two more bytes for the CRLF
        newLen = p - header + hdrLen;            // delimiter before POST section
        if (newLen <= HEADER_SIZE) {
            p += sprintf(p, "%s\r\n", pNode->payloadData);
        }
    }

    // TODO: Handle "buffer to small to hold all headers" error

    // Add CRLF delimiter before POST data section
    hdrLen = 2;
    newLen = p - header + hdrLen;
    if (newLen <= HEADER_SIZE) {
        p += sprintf(p, "%s", "\r\n");
    }

    len = p - header;
    meme2a( header , header , len);

    if (pResponse->pConfig->protocol == PROT_FASTCGI || pResponse->pConfig->protocol == PROT_SECFASTCGI) {
        rc = FCGX_PutStr( header , len , pResponse->pConfig->fcgi.out);
    } else {
        if (isSecure(pResponse->pConfig)) {
            rc = gsk_secure_soc_write(pResponse->pConfig->sessionHandle, header, len, &bytesSent);
            if (rc != GSK_OK) {
                il_joblog("Error on writing chunk (xlate) to socket. GSKit error code: %d", rc);
            }
        }
        else {
            rc = write(pResponse->pConfig->clientSocket, header , len);
        }
    }
}
/* ---------------------------------------------------------------------------
   Split the url at "?" into resource, and queryString
   --------------------------------------------------------------------------- */
static void parseQueryString (PREQUEST pRequest)
{
    pRequest->resource.String = pRequest->url.String;
    pRequest->queryString.String = memchr(pRequest->url.String, 0x3F, pRequest->url.Length);
    if (pRequest->queryString.String) {
        // don't need the query string delimiter ? in the query string value
        pRequest->queryString.String++;
        pRequest->queryString.Length = pRequest->protocol.String - pRequest->queryString.String;
        // -1 because we don't want the delimiter (?) in the resource url
        pRequest->resource.Length = pRequest->queryString.String - pRequest->url.String - 1;
    } else {
        pRequest->resource.Length = pRequest->url.Length;
    }
}

/* ---------------------------------------------------------------------------
   Produce a key/value list of form or query string

   --------------------------------------------------------------------------- */
PSLIST parseParms ( LVARPUCHAR parmString)
{
    PSLIST pParmList;
    PUCHAR parmEnd, begin, end, split;
    if (parmString.String == NULL) {
        return NULL;
    }

    pParmList = sList_new ();

    begin =  parmString.String;
    end    = begin + parmString.Length;
    while (begin < end) {

        LVARPUCHAR key;
        LVARPUCHAR value;

        parmEnd = memchr(begin, 0x26, end - begin ); // Split at the &

        // last parameter?
        if (parmEnd == NULL) {
            parmEnd = *end == '\0' ? end : end - 1 ; // Omit the "blank" separator !!TODO Adjust the parm string
        }

        split= memchr(begin, 0x3D, parmEnd - begin ); // Split at the =
        if (split == null) break;

        // Got the components, now store in the list
        key.String = begin;
        key.Length = split - begin;

        split++;
        value.String = split;
        value.Length = parmEnd - split;

        // The key / value pair are ready
        sList_pushLVPC (pParmList , &key , &value);

        // Next iteration
        begin = parmEnd + 1; // After the ? mark
    }

    return pParmList;
}

PSLIST parseResource(LVARPUCHAR resource)
{
    if (resource.String == NULL) {
        return NULL;
    }

    PSLIST pResourceSegments = sList_new();
    char * SLASH = "\x2f"; // "/" = 0x2f in UTF-8
    
    int segmentStart = -1;
  
    int i = 0;
  
    LVARPUCHAR segment;
  
    for (i = 0; i <= resource.Length; i++) {
        if (resource.String[i] == *SLASH || i == resource.Length) {
            if (segmentStart == -1) {
                segmentStart = i;
            }
            else if (segmentStart >= 0) {
                segment.Length = i - segmentStart - 1;
                segment.String = resource.String + segmentStart + 1;
                segmentStart = i;
                sList_push(pResourceSegments, sizeof(LVARPUCHAR), &segment, OFF);
                
            }
        }
    }
    
    return pResourceSegments;
}

/* ---------------------------------------------------------------------------
   Produce a key/value list of the request headers
   --------------------------------------------------------------------------- */
static void parseHeaders (PREQUEST pRequest)
{
    static char eol [2]  = { 0x0d , 0x0a};

    PUCHAR headend , begin, end, split;

    pRequest->headerList = sList_new ();

    begin =  pRequest->headers.String;
    headend = begin + pRequest->headers.Length;
    while (begin < headend) {
        LVARPUCHAR key;
        LVARPUCHAR value;

        for (;*begin == 0x20; begin ++); // Skip blank(s)
        end  = memmem(begin, headend - begin , eol , 2); // Find end of line
        if (end == null) { // end of line not found => end of headers
            end = headend;
        }
        split= memchr(begin, 0x3A, end - begin ); // Split at the : colon
        if (split == null) break;

        // Got the components, now store in the list
        key.String = begin;
        key.Length = split - begin;

        split++;
        for (;*split == 0x20; split++); // Skip blank(s)
        value.String = split;
        value.Length = end - split;

        // The key / value pair are ready
        sList_pushLVPC (pRequest->headerList , &key , &value);

        // Next iteration
        begin = end + 2; // After the eol mark
    }
}
/* ---------------------------------------------------------------------------
   Return string of header values
   Note - the keys are in ASCII so we have to convert. memicmp only works on EBCDIC
   --------------------------------------------------------------------------- */
PLVARPUCHAR findHeader(PSLIST headerList ,  PUCHAR key)
{
    PSLISTNODE pNode;
    int  keyLen= strlen(key);
    UCHAR aKey [256];

    if (keyLen >= sizeof(aKey)) return NULL;

    for (pNode = headerList->pHead; pNode; pNode=pNode->pNext) {
        PSLISTKEYVAL header = pNode->payloadData;
        if (keyLen == header->key.Length) {
            mema2e(aKey , header->key.String , keyLen); // The headers are in ASCII
            if (memicmp (key , aKey , keyLen) == 0) {
                return &header->value;
            }
        }
    }
    return NULL;
}
/* ---------------------------------------------------------------------------
   Copy a header value into "value" that holds "size" bytes; a longer value
   is cut, the result is always zero terminated
   --------------------------------------------------------------------------- */
PUCHAR getHeaderValue(PUCHAR  value, LONG size, PSLIST headerList ,  PUCHAR key)
{
    PLVARPUCHAR pValue = findHeader (headerList , key);
    LONG len;

    *value = '\0';
    if (pValue == NULL || size <= 0) return value;
    len = pValue->Length;
    if (len > size - 1) len = size - 1;
    substr(value , pValue->String ,  len);
    return value;
}
/* ---------------------------------------------------------------------------
   Number of headers named "key"
   --------------------------------------------------------------------------- */
static int countHeader (PSLIST headerList ,  PUCHAR key)
{
    PSLISTNODE pNode;
    int  keyLen= strlen(key);
    int  n = 0;
    UCHAR aKey [256];

    if (keyLen >= sizeof(aKey)) return 0;
    for (pNode = headerList->pHead; pNode; pNode=pNode->pNext) {
        PSLISTKEYVAL header = pNode->payloadData;
        if (keyLen == header->key.Length) {
            mema2e(aKey , header->key.String , keyLen); // The headers are in ASCII
            if (memicmp (key , aKey , keyLen) == 0) n++;
        }
    }
    return n;
}
/* ---------------------------------------------------------------------------
   Content-Length (ASCII): digits only, no more than MAX_CONTENT_LENGTH.
   No header is 0. Returns -1 when it is not a valid length
   --------------------------------------------------------------------------- */
static LONG parseContentLength (PLVARPUCHAR value)
{
    LONG res = 0;
    BOOL digits = FALSE;
    PUCHAR s, end;

    if (value == NULL) return 0;
    s   = value->String;
    end = s + value->Length;
    for (;s < end && (*s == 0x20 || *s == 0x09); s++);   // ASCII blank / tab
    for (;s < end && *s >= 0x30 && *s <= 0x39; s++) {
        if (res > (MAX_CONTENT_LENGTH - 9) / 10) return -1; // before it can wrap
        res = 10*res + (*s - 0x30);
        digits = TRUE;
    }
    for (;s < end && (*s == 0x20 || *s == 0x09); s++);
    if (s != end) return -1;
    return digits ? res : -1;
}
/* ---------------------------------------------------------------------------
   Parse this:
   GET / HTTP/1.1??Host: dksrv133:44001??Con
   --------------------------------------------------------------------------- */
// lookForHeaders returns:
#define LFH_MORE 0   // no complete header yet
#define LFH_DONE 1   // header parsed
#define LFH_BAD  -1  // not a valid request (Content-Length) - drop it
int lookForHeaders ( PREQUEST pRequest, PUCHAR buf , ULONG bufLen)
{
    PUCHAR begin , next, lineEnd, eoh;
    PUCHAR end = buf + bufLen;
    static char eol [4]  = { 0x0d , 0x0a , 0x0d , 0x0a};
    UCHAR temp [256];
    LONG  contentLength;

    // Skip CR / LF before the request line (a client may send a CRLF after a
    // body) - within the data received
    for (; buf < end && (*buf == 0x0d || *buf == 0x0a); buf++);
    bufLen = end - buf;

    // No end-of-headers in this buffer, the just continue
    eoh = (bufLen >= 4) ? memmem ( buf ,bufLen , eol , 4) : NULL;
    if (eoh == NULL)      return LFH_MORE;

    // got the end of header; Now parse the HTTP header
    pRequest->completeHeader.String = buf;
    pRequest->completeHeader.Length = eoh - buf;

    // The request line ends at the first CRLF - at eoh when there are no headers
    lineEnd = memmem ( buf , (eoh - buf) + 2 , eol , 2);

    // Headers
    pRequest->headers.String = lineEnd + 2;
    pRequest->headers.Length = (eoh > lineEnd) ? eoh - pRequest->headers.String : 0;

    // Request line: method SP url SP protocol - all within the line
    begin = buf;
    for (;begin < lineEnd && *begin== 0x20; begin ++); // Skip blank(s)
    next = memchr(begin, 0x20, lineEnd - begin);
    if (next == NULL || next == begin) return LFH_BAD;
    pRequest->method.String = begin;
    pRequest->method.Length = next - begin;

    // url
    begin = next;
    for (;begin < lineEnd && *begin== 0x20; begin ++); // Skip blank(s)
    next = memchr(begin, 0x20, lineEnd - begin);
    if (next == NULL || next == begin) return LFH_BAD;
    pRequest->url.String = begin;
    pRequest->url.Length = next - begin;

    // Protocol
    begin = next;
    for (;begin < lineEnd && *begin== 0x20; begin ++); // Skip blank(s)
    if (begin >= lineEnd) return LFH_BAD;
    pRequest->protocol.String = begin;
    pRequest->protocol.Length = lineEnd - begin;


    // The request is now parsed into raw components:
    parseQueryString (pRequest);
    parseHeaders (pRequest);
    pRequest->parmList = parseParms(pRequest->queryString);
    pRequest->resourceSegments = parseResource(pRequest->resource);


    // Request smuggling: one Content-Length only, and no Transfer-Encoding
    // (a chunked request body is not supported - it would be read as the next
    // request)
    if (countHeader (pRequest->headerList, "content-length") > 1
    ||  findHeader  (pRequest->headerList, "transfer-encoding") != NULL) {
        pRequest->contentLength = 0;
        return LFH_BAD;
    }
    contentLength = parseContentLength(findHeader (pRequest->headerList, "content-length"));
    if (contentLength < 0) {
        pRequest->contentLength = 0;
        return LFH_BAD;
    }
    pRequest->contentLength = contentLength;

    // Only what is recived so far - the rest is returned in "receivePayload"
    // A client may send more than it declares (pipelining or a bad request):
    // never take more than Content-Length from this buffer
    if (pRequest->contentLength > 0) {
        pRequest->content.String = eoh + 4;
        pRequest->content.Length = bufLen - ( pRequest->content.String - buf );
        if (pRequest->content.Length > pRequest->contentLength) {
            pRequest->content.Length = pRequest->contentLength;
        }
    }

    return LFH_DONE;

}
/* --------------------------------------------------------------------------- */
// Returns TRUE when the whole body is received. Otherwise content.Length is
// what arrived and the request must not be run
static BOOL receivePayload (PREQUEST pRequest)
{
    PUCHAR buf = memAlloc (pRequest->contentLength +1); // Add a null termination character
    PUCHAR bufwin , end;
    LONG rc;
    int bytes_received;

    if (buf == NULL) {
        pRequest->content.String = NULL;
        pRequest->content.Length = 0;
        return FALSE;
    }

    // What is already receved - lookForHeaders keeps it within contentLength
    if (pRequest->content.Length > pRequest->contentLength) {
        pRequest->content.Length = pRequest->contentLength;
    }
    memcpy ( buf , pRequest->content.String , pRequest->content.Length);
    bufwin = buf + pRequest->content.Length;

    // Build up the previous and the rest
    buf [pRequest->contentLength] = '\0';  // Ensure it will always be a null terminated string if used that way
    pRequest->content.String = buf;
    pRequest->content.Length = pRequest->contentLength;

    end = buf + pRequest->contentLength;
    while (bufwin < end) {
        rc = socketWait (pRequest->pConfig->clientSocket, MAX_PAYLOAD_WAIT);
        if (rc <= 0) break;

        if (isSecure(pRequest->pConfig)) {
            rc = gsk_secure_soc_read(pRequest->pConfig->sessionHandle, bufwin, end - bufwin, &bytes_received);
            if (rc != GSK_OK) {
                il_joblog("Error on reading data from socket. GSKit error code: %d", rc);
                break;
            }
            if (bytes_received == 0) break;
            bufwin += bytes_received;
        } else {
            rc = read(pRequest->pConfig->clientSocket, bufwin, end - bufwin);
            if (rc < 0) {
                il_joblog("Error on reading data from socket: Error code: %d", errno);
                break;
            } else if (rc == 0) {
                break;
            } else {
                bufwin += rc;
            }
        }
    }

    // Only what was received - never memory that was not filled
    pRequest->content.Length = bufwin - buf;
    *bufwin = '\0';
    return (bufwin == end);
}

/* --------------------------------------------------------------------------- */
static BOOL receiveHeaderHTTP (PREQUEST pRequest)
{
    PUCHAR buf = memAlloc (SOCMAXREAD);
    PUCHAR bufWin = buf;
    ULONG  bufLen = 0;
    LONG   rc;
    int bytes_received;
    BOOL   isLookingForHeaders = true;

    // Load the complete request data
    for(;;) {
        rc = socketWait (pRequest->pConfig->clientSocket, MAX_HEADER_WAIT);
        if (rc <= 0) {
            memFree(&buf);
            return true;
        }

        if (isSecure(pRequest->pConfig)) {
            rc = gsk_secure_soc_read(pRequest->pConfig->sessionHandle, bufWin, SOCMAXREAD - bufLen, &bytes_received);
            if (rc != GSK_OK) {
                il_joblog("Error on reading data from socket. GSKit error code: %d", rc);
                memFree(&buf);
                return true;
            } else if (bytes_received == 0) {
                memFree(&buf);
                return true;
            }
        } else {
            rc = read(pRequest->pConfig->clientSocket , bufWin , SOCMAXREAD - bufLen);
            if (rc <= 0) {
                memFree(&buf);
                return true;
            }

            bytes_received = rc;
        }

        bufLen += bytes_received;
        bufWin += bytes_received;
        if (isLookingForHeaders) {
            int lfh;
            // CR / LF before the request line (after a previous body): drop
            // them here, so completeHeader.String stays the buffer we allocated
            PUCHAR first = buf;
            for (; first < bufWin && (*first == 0x0d || *first == 0x0a); first++);
            if (first > buf) {
                bufLen = bufWin - first;
                memmove (buf , first , bufLen);
                bufWin = buf + bufLen;
            }
            lfh = lookForHeaders ( pRequest , buf, bufLen);
            if (lfh == LFH_BAD) {
                pRequest->completeHeader.String = NULL; // it is buf - freed here
                memFree(&buf);
                return true;
            }
            if (lfh == LFH_DONE) {
                if (pRequest->contentLength) {
                    if (! receivePayload (pRequest)) {
                        return true; // incomplete body: do not run the request
                    }
                }
                isLookingForHeaders = false;
                // memFree(&buf); !! Dont !! this is now pRequest->completeHeader.String
                return false; // TODO - Now only GET - no payload
            }
        }
    }
}

/* --------------------------------------------------------------------------- */
// Depending of the protocol, we have to set lo-level I/O
/* --------------------------------------------------------------------------- */
static void setCallbacks (PCONFIG pConfig)
{
    switch (pConfig->protocol) {
        case PROT_DEFAULT:
        case PROT_HTTP:
        case PROT_HTTPS:
            receiveHeader = receiveHeaderHTTP;
            break;
        case PROT_FASTCGI:
        case PROT_SECFASTCGI:
            receiveHeader =  fcgiReceiveHeader;
            break;
        default:
            il_joblog ("Invalid protocol types %d" , pConfig->protocol);
            exit(-1);
    }
}
/* --------------------------------------------------------------------------- *\
    Handle :
    il_addRoute  (config : myServives: IL_ANY : '^/services/' : '(application/json)|(text/json)');
\* --------------------------------------------------------------------------- */
void runServletByRouting (PREQUEST pRequest, PRESPONSE pResponse, SERVLET servlet)
{
    UCHAR msgbuf[100];

    if (pRequest->pConfig->router == NULL) return;

    if (servlet) {
        servlet(pRequest, pResponse);
    }
    else {
        il_joblog( "No routing found for request"); // TODO add resource to output
        pResponse->status = 404;
        putChunk(pResponse, "", 0); // TODO add not found message
    }
}

/* --------------------------------------------------------------------------- *\
    The routes are matched in CCSID 37: il_addRoute gets the pattern in 37 (the
    prototype converts it) and compiles it in the POSIX locale (37). So the resource
    goes from ASCII (1252) to 37 - byte for byte, so the match offsets are offsets in
    the request's resource as well. It went through the 1252 to 277 table before:
    a route with $ # @ ! [ ] { } | ^ ~ in it never matched a URL holding them.
\* --------------------------------------------------------------------------- */
static UCHAR x1252to37 [256];
static pthread_once_t x1252to37once = PTHREAD_ONCE_INIT;
static void x1252to37init (void)
{
    UCHAR all [256];
    int i;
    for (i = 0; i < 256; i++) all[i] = i;
    XlateBuf (x1252to37 , all , 256 , 1252 , 37);
}
static void resource2route (PUCHAR out, PUCHAR in, LONG len)
{
    pthread_once (&x1252to37once , x1252to37init);
    for (; len > 0; len--) {
        *(out++) = x1252to37[*(in++)];
    }
}
/* --------------------------------------------------------------------------- */
PROUTING findRoute(PCONFIG pConfig, PREQUEST pRequest) {
    PROUTING matchingRouting = NULL;
    PSLIST pRouts;
    PSLISTNODE pRouteNode;
    PUCHAR end;
    PUCHAR l_resource;

    // No routing  - simple direct servlet
    if (pConfig->router == NULL) {
        return null;
    }

    pRouts = pConfig->router;
    pRequest->pRouting = NULL;
    
    // the resource in CCSID 37, as the routes are compiled (the headers are in ASCII)
    l_resource = memAlloc(pRequest->resource.Length +1);
    resource2route(l_resource ,  pRequest->resource.String , pRequest->resource.Length);
    l_resource[pRequest->resource.Length] = '\0';  // Need it as a string

    // Terminate at parameters ( if any)
    end = strchr(l_resource , '?');
    if (end) {
        *end = '\0';
    }

    for (pRouteNode = pRouts->pHead; pRouteNode ; pRouteNode = pRouteNode->pNext) {

        PROUTING pRouting = pRouteNode->payloadData;

        if (httpMethodMatchesEndPoint(&pRequest->method, pRouting->routeType)) {
            regmatch_t groupArray[pRouting->parmNumbers+1];
            int g;
            PUCHAR value;
            // Execute regular expression
            // If non is given then it is a match as well. That counts for a "match all"
            int rc = pRouting->routeReg == NULL ? 0 : regexec(pRouting->routeReg, l_resource, pRouting->parmNumbers+1 , groupArray, 0);
            if (rc == 0) { // Match found
                for (g = 1; g <= pRouting->parmNumbers; g++) {
                    if (groupArray[g].rm_so == (size_t)-1)
                        break;  // No more groups
                    // Now make space for the UTF-8 version of the data    
                    value = memAlloc (groupArray[g].rm_eo - groupArray[g].rm_so + 1);
                    substr( value, pRequest->resource.String + groupArray[g].rm_so, groupArray[g].rm_eo - groupArray[g].rm_so) ;  
                    pRequest->parmValue[g-1] = value;
                }
                matchingRouting = pRouting;
                break;
            }
        }
    }

    memFree (&l_resource);

    return matchingRouting;
}
#pragma convert(1252)
BOOL httpMethodMatchesEndPoint(PLVARPUCHAR requestMethod, ROUTETYPE endPointRouteType)
{
    ROUTETYPE requestRouteType;

    if (endPointRouteType == IL_ANY) {
        return true;
    }
    else if (lvpcIsEqualStr (requestMethod, "GET")) {
        requestRouteType = IL_GET;
    }
    else if (lvpcIsEqualStr (requestMethod, "HEAD")) {
        requestRouteType = IL_HEAD;
    }
    else if (lvpcIsEqualStr (requestMethod, "PUT")) {
        requestRouteType = IL_PUT;
    }
    else if (lvpcIsEqualStr (requestMethod, "POST")) {
        requestRouteType = IL_POST;
    }
    else if (lvpcIsEqualStr (requestMethod, "DELETE")) {
        requestRouteType = IL_DELETE;
    }
    else if (lvpcIsEqualStr (requestMethod, "PATCH")) {
        requestRouteType = IL_PATCH;
    }
    else if (lvpcIsEqualStr (requestMethod, "OPTIONS")) {
        requestRouteType = IL_OPTIONS;
    }
    else {
      return false;
    }

    return endPointRouteType & requestRouteType;
}
#pragma convert(0)

/* --------------------------------------------------------------------------- */
BOOL runPlugins (PSLIST plugins , PREQUEST pRequest, PRESPONSE pResponse)
{
    PSLISTNODE pPluginNode;

    if (plugins) {
        for (pPluginNode = plugins->pHead; pPluginNode ; pPluginNode = pPluginNode->pNext) {
            PPLUGIN  pPlugin =  pPluginNode->payloadData;
            if  (OFF == pPlugin->servlet ( pRequest, pResponse)) {
                return false;
            }
        }
    }
    return true;
}
/* --------------------------------------------------------------------------- */
static void cleanupTransaction (PREQUEST pRequest , PRESPONSE pResponse)
{
    int i;
    PROUTING pRoute = pRequest->pRouting;                 
    if (pRoute) {                                         
        for (i = 0 ; i < pRoute->parmNumbers ; i++ ) {    
            memFree(&pRequest->parmValue[i]);             
        }                                                 
    }                                                     

    sList_free (pRequest->headerList);
    sList_free (pRequest->parmList);
    sList_free (pRequest->resourceSegments);
    sList_free (pResponse->headerList);

    if (pRequest->threadMem) {
        jx_NodeDelete(pRequest->threadMem);
        pRequest->threadMem = NULL;
    }
    memFree(&pRequest->completeHeader.String);
    memFree(&pRequest->content.String);
}

/* --------------------------------------------------------------------------- */
static void * serverThread (PINSTANCE pInstance)
{
    REQUEST  request;
    RESPONSE response;
    BOOL     allSaysGo;
    volatile PRESPONSE pResponse;
    PROUTING matchingRouting;
    BOOL     connected = true; 
    UCHAR    temp [256]; 
    PVOID serverCertNode = NULL;
    PVOID clientCertNode = NULL;
    
    if(! pInstance->config.isWorker) 
    {
        pthread_detach(pthread_self());
    }   

    if (isSecure(&(pInstance->config))) {
        if (pInstance->config.tlsServerCertEnabled) {
            serverCertNode = jx_NewObject(NULL);
            addCertificateDetails(&(pInstance->config.envHandle), serverCertNode, GSK_LOCAL_CERT_INFO);
        }

        if (clientAuthMode(&(pInstance->config)) != CLIENT_AUTH_MODE_NONE) {
            clientCertNode = jx_NewObject(NULL);
            addClientCertificateValidationResult(&(pInstance->config.sessionHandle), clientCertNode);

            if (tlsClientCertEnabled(&(pInstance->config))) {
                addCertificateDetails(&(pInstance->config.sessionHandle), clientCertNode, GSK_PARTNER_CERT_INFO);
            }
        }
    }

    while (pInstance->config.clientSocket > 0 && connected) {
        memset(&request  , 0, sizeof(REQUEST));
        memset(&response , 0, sizeof(RESPONSE));
        request.pConfig = &pInstance->config;
        response.pConfig = &pInstance->config;
        if (receiveHeader(&request)) {
            // a request that was (partly) parsed is not run - free what it has
            cleanupTransaction (&request , &response);
            break;
        }
        response.firstWrite = true;
        response.status = 200;
        str2vc(&response.contentType , "text/html");
        str2vc(&response.charset     , "UTF-8");
        str2vc(&response.statusText  , "OK");
        response.headerList = sList_new();

        pResponse = &response;
        
        request.threadMem = (PVOID) jx_NewObject(NULL);
        if (isSecure(&(pInstance->config))) {
            if (serverCertNode != NULL) {
                PJXNODE tlsCertNode = jx_GetOrCreateNode(request.threadMem, "/ileastic/certificate");
                jx_NodeMoveInto(tlsCertNode, "server", serverCertNode);
            }

            if (clientCertNode != NULL) {
                PJXNODE tlsCertNode = jx_GetOrCreateNode(request.threadMem, "/ileastic/certificate");
                jx_NodeMoveInto(tlsCertNode, "client", clientCertNode);
            }
        }

        #pragma exception_handler(handleServletException, pResponse, _C1_ALL, _C2_MH_ESCAPE, _CTLA_HANDLE)
        matchingRouting = findRoute(request.pConfig, &request);
        if (matchingRouting) {
            request.routeId.Length = matchingRouting->routeId.Length;
            memcpy(request.routeId.String, matchingRouting->routeId.String, matchingRouting->routeId.Length); 
            request.pRouting = matchingRouting;
        }
        
        allSaysGo = runPlugins (request.pConfig->pluginPreRequest , &request , &response);
        if (allSaysGo) {
            if (pInstance->servlet) {
                pInstance->servlet (&request , &response);
            } else {
                runServletByRouting (&request , &response, matchingRouting ? matchingRouting->servlet:null);
            }
            runPlugins (request.pConfig->pluginPostResponse , &request , &response);
        }
        #pragma disable_handler

        putChunkEnd (&response);

        if ( 0 == memicmpascii (getHeaderValue (temp , sizeof(temp), request.headerList, "connection") , "close" , 5)) {
            connected = false;
        } 

        // Clean up this roundtrip 
        cleanupTransaction (&request , &response);
    }

    if (isSecure(&(pInstance->config))) {
        gsk_secure_soc_close(&(pInstance->config.sessionHandle));
    }

    close(response.pConfig->clientSocket);
    if(! pInstance->config.isWorker) 
    {
        pthread_exit(NULL);
    }
    memFree(&pInstance);
    return NULL;
}
/* --------------------------------------------------------------------------- */
static void * schedulerThread (PCONFIG pConfig)
{
    ULONG sec =0;
    for(;;) {
        sleep(1);
        // The config structure uninitialized default to BLANK 0404040 :(
        if (pConfig->schedulerTimer < 100000 && pConfig->scheduler
        && (shutdownFlag || sec ++ > pConfig->schedulerTimer)) {
            LGL run = pConfig->scheduler(pConfig);
            if (run == OFF) exit(0);
            sec =0;
        }
        if (shutdownFlag) exit(0);
    }
}
/* --------------------------------------------------------------------------- */
void handleServletException(_INTRPT_Hndlr_Parms_T * __ptr128 parms) {
    PRESPONSE * pResponse = parms->Com_Area;
    PRESPONSE response = *pResponse;
    response->status = 500;
    putChunkXlate(response, "Internal Server Error", 21);
}

/* --------------------------------------------------------------------------- */
static int montcp(int errcde)
{
   if (errcde == 3448) { // TCP/IP is not running yet
      sleep(60);
   }
   return errcde;
}
/* --------------------------------------------------------------------------- */
static void FormatIp(PUCHAR out, ULONG in)
{
   PUCHAR p = (PUCHAR) &in;
   USHORT t[4];
   UCHAR str[16];
   int i;
   for (i=0; i<4 ;i++) {
     t[i] = p[i];
   }
   sprintf(out, "%d.%d.%d.%d" , t[0], t[1],t[2] ,t[3]);
}

/* --------------------------------------------------------------------------- */
/* Set up a new connection                                                     */
/* --------------------------------------------------------------------------- */
static BOOL getSocket(PCONFIG pConfig)
{
    static struct sockaddr_in serveraddr, client;
    int on = 1;
    int errcde;
    int rc;

    UCHAR interface  [32];
    vc2strcpy(interface , &pConfig->interface);

    if (isSecure(pConfig)) {
        rc = setupGskitEnvironment(pConfig);
        if (rc == 0) {
            il_joblog("Using HTTPS");
        } else {
            il_joblog("Error setting up GSKit environment. Error code: %d.", rc);
            return false;
        }
    }

    // Get a socket descriptor
    if ((pConfig->mainSocket = socket(AF_INET, SOCK_STREAM, 0)) < 0)  {
        errcde = montcp(errno);
        il_joblog( "socket error: %d - %s" , (int) errcde, strerror((int) errcde));
        return false;
    }

    // Allow socket descriptor to be reuseable
    rc = setsockopt(
        pConfig->mainSocket, SOL_SOCKET,
        SO_REUSEADDR,
        (char *)&on,
        sizeof(on)
    );

    if (rc < 0) {
        errcde = montcp(errno);
        il_joblog( "setsockop error: %d - %s" ,(int) errcde, strerror((int) errcde));
        close(pConfig->mainSocket);
        return false;
    }

    // bind to interface / port
    memset(&serveraddr, 0x00, sizeof(struct sockaddr_in));
    serveraddr.sin_family        = AF_INET;
    serveraddr.sin_port          = htons(pConfig->port);

    if (strspn (interface , "0123456789.") == strlen(interface)) {
        serveraddr.sin_addr.s_addr   = inet_addr(interface);
    } else {
        serveraddr.sin_addr.s_addr   = htonl(INADDR_ANY);
    }


   rc = bind(pConfig->mainSocket,  (struct sockaddr *)&serveraddr, sizeof(serveraddr));
   if (rc < 0) {
      errcde = montcp(errno);
      il_joblog( "bind error : %d - %s" ,(int) errcde, strerror((int) errcde));
      close(pConfig->mainSocket);
        return false;
   }

    // Up to XXX clients can be queued
    rc = listen(pConfig->mainSocket, SOMAXCONN);
    if (rc < 0)  {
        errcde = montcp(errno);
        close(pConfig->mainSocket);
        il_joblog( "Listen error: %d - %s" ,(int) errcde, strerror((int) errcde));
        return false;
    }

    // So fare we are ready
    return true;
}

/* ------------------------------------------------------------- *\
   returns:
      0=Time out
      >0 : OK data ready
      <0 :Error
\* ------------------------------------------------------------- */
int socketWait (int sd , int sec)
{
    int rc;
    fd_set fd;
    struct timeval timeout;
    timeout.tv_sec  = sec;
    timeout.tv_usec = 0;

    // select()  - wait for data to be read.
    FD_ZERO(&fd);
    FD_SET(sd,&fd);
    rc = select(sd+1,&fd,NULL,NULL,&timeout);
    if (rc < 0) {
        il_joblog ("select() failed: %s", strerror(errno));
    }
    return rc;
}
/* ------------------------------------------------------------- */
void setMaxSockets(void)
{
    int     maxFiles;
    APIRET   apiret;
    LONG     pcbReqCount = 0;
    ULONG    pcbCurMaxFH = 0;

    // Setup max number of sockes
    maxFiles = sysconf(_SC_OPEN_MAX);
    apiret = DosSetRelMaxFH(&pcbReqCount,  &pcbCurMaxFH);
    pcbReqCount = FD_SETSIZE  - pcbCurMaxFH;
    apiret = DosSetRelMaxFH(&pcbReqCount,  &pcbCurMaxFH);
    maxFiles = sysconf(_SC_OPEN_MAX);

}
/* ------------------------------------------------------------- *\
    Set up a signal handling procedure to handle the
    asynchronous signal SIGTERM being generated by
    ENDJOB, ENBSBS, or PWRDWNSYS when the *CNTRLD option is
    specified for the OPTION keyword
\* ------------------------------------------------------------- */
void catcher( int sig) {
    shutdownFlag = true;
}
void setShutdownHandler (void)
{
    struct sigaction sigact, osigact;

    sigemptyset( &sigact.sa_mask );
    sigact.sa_flags = 0;
    sigact.sa_handler = catcher;
    sigaction( SIGTERM, &sigact, &osigact );
}
/* ------------------------------------------------------------- *\
    Load this from environment if set, overidding values;
    VARCHAR64   interface;
    int         port;
    PROTOCOL    protocol;
    VARCHAR256  certificateFile;
    VARCHAR64   certificatePassword;
\* ------------------------------------------------------------- */
static void loadConfigFromEnvironment (PCONFIG pConfig)
{
    PUCHAR pEnvVal;

    pEnvVal = getenv("I_INTERFACE");
    if (pEnvVal) {
        str2vc (&pConfig->interface , pEnvVal );
    } 

    pEnvVal = getenv("I_PORT");
    if (pEnvVal) {
        pConfig->port = atoi(pEnvVal);
    } 

    pEnvVal = getenv("I_PROTOCOL");
    if (pEnvVal) {
        if        (0==strcmp(pEnvVal, "HTTP")) {
            pConfig->protocol = PROT_HTTP;
        } else if (0==strcmp(pEnvVal, "HTTPS")) {
            pConfig->protocol = PROT_HTTPS;
        } else if (0==strcmp(pEnvVal, "FASTCGI")) {
            pConfig->protocol = PROT_FASTCGI;
        } else if (0==strcmp(pEnvVal, "SECFASTCGI")) {
            pConfig->protocol = PROT_SECFASTCGI;
        }
    }

    pEnvVal = getenv("I_CERTIFICATE");
    if (pEnvVal) {
        str2vc (&pConfig->certificateFile , pEnvVal );
    } 

    pEnvVal = getenv("I_CERTIFICATE_PASSWORD");
    if (pEnvVal) {
        str2vc (&pConfig->certificatePassword , pEnvVal );
    } 

    pEnvVal = getenv("I_ISWORKER");
    if (pEnvVal) {
        pConfig->isWorker = true;
    } 
}
/* ------------------------------------------------------------- */
void il_listen (PCONFIG pConfig, SERVLET servlet)
{
    PNPMPARMLISTADDRP pParms = _NPMPARMLISTADDR();
    BOOL     resetSocket = TRUE;
    pthread_attr_t attr;
    pthread_t  pSchedulerThread;
    int rc;
    int pipe_fdmap[2];
    int spawn_fdmap[2];
    char *spawn_argv[1];
    struct inheritance inherit;
    VARCHAR256 pWorkerProgram;

    if(pConfig->threadingMode == TM_JOB && (pConfig->workerProgram.String[0] == 0x40 
            || strcmp(vc2str(&pConfig->workerProgram), "*SELF") == 0)) {
        pWorkerProgram = il_getCallingProgramPath();
        pConfig->workerProgram.Length = pWorkerProgram.Length;
        memcpy(pConfig->workerProgram.String , &pWorkerProgram.String, pWorkerProgram.Length);
    }
    loadConfigFromEnvironment ( pConfig);

    rc = pthread_attr_init(&attr);
    if (rc == -1) {
        perror("error in pthread_attr_init");
        exit(1);
    }

    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (rc == -1) {
        perror("error in pthread_attr_setdetachstate");
        exit(2);
    }

    rc = pthread_create(&pSchedulerThread , &attr, schedulerThread , pConfig);
    setShutdownHandler ();
    setMaxSockets();
    pConfig->a2e = XlateXdOpen (1208, 0);
    pConfig->e2a = XlateXdOpen (0 , 1208);

    setCallbacks (pConfig);

    // Infinit loop
    for (;;) {
        pthread_t  pServerThread;

        PINSTANCE pInstance;
        int clientSocket;
        struct sockaddr_in serveraddr, client;
        int clientSize;
        int errcde;

        if(pConfig->isWorker == 0x40 || (unsigned char)pConfig->isWorker == 0xF0) pConfig->isWorker = false;

        // Initialize connection
        if(!pConfig->isWorker) {
            if (resetSocket) {
                if ( ! getSocket(pConfig) ) {
                    sleep(5);
                    continue;
                }
                resetSocket = false;
            }
        }

        if (pConfig->protocol == PROT_FASTCGI
        ||  pConfig->protocol == PROT_SECFASTCGI) {
            // Setup arguments to pass
            PINSTANCE pInstance = memAlloc(sizeof(INSTANCE));
            memcpy(&pInstance->config , pConfig , sizeof(CONFIG));
            pInstance->config.clientSocket = 32760;
            pInstance->servlet = pParms->OpDescList->NbrOfParms >= 2 ? servlet : NULL;
            serverThread (pInstance);
            return ;
        }

        // accept() the incoming connection request.
        clientSize = sizeof(client);
        if(!pConfig->isWorker) {
            clientSocket = accept(pConfig->mainSocket,  (struct sockaddr *)   &client, &clientSize);
            if (clientSocket < 0 ) {
                errcde = montcp(errno);
                resetSocket = TRUE;
                close(pConfig->mainSocket);
                il_joblog( "Accept error: %d - %s" ,(int) errcde, strerror((int) errcde));
                continue;
            }

            // Disable Nagle on accepted HTTP sockets.
            int tcpNoDelay = 1;

            rc = setsockopt(
                clientSocket,
                IPPROTO_TCP,
                TCP_NODELAY,
                (char *)&tcpNoDelay,
                sizeof(tcpNoDelay)
            );

            if (rc < 0) {
                errcde = montcp(errno);
                il_joblog(
                    "setsockopt TCP_NODELAY error: %d - %s",
                    (int) errcde,
                    strerror((int) errcde)
                );
            }
        } else {
            clientSocket = 1;
            errcde = read(0, &client, sizeof(client));
            if (rc == -1) {
                il_joblog( "Read error: %d - %s" ,(int) errcde, strerror((int) errcde));
                return;
            }
            close(0);
        }

        if (isSecure(pConfig) && setupSecureSocket(pConfig, clientSocket) != 0)  {
            il_joblog("Error setting up secure socket");
            continue;
        }

        // virker ikke:    sprintf(RemoteIp   , "%s" , inet_ntoa(client.sin_addr));
        pConfig->rmtTcpIp = client.sin_addr.s_addr;
        FormatIp(pConfig->rmtHost , client.sin_addr.s_addr);
        pConfig->rmtPort = client.sin_port;

        // Setup arguments to pass
        pInstance = memAlloc(sizeof(INSTANCE));
        memcpy(&pInstance->config , pConfig , sizeof(CONFIG));
        pInstance->config.clientSocket   = clientSocket;
        pInstance->servlet = pParms->OpDescList->NbrOfParms >= 2 ? servlet : NULL;

        if(pConfig->isWorker) {
            serverThread(pInstance);
            return;
        }

        switch (pConfig->threadingMode) {
            case TM_DEFAULT:
            case TM_THREAD:
                rc = pthread_create(&pServerThread , &attr, serverThread , pInstance);
                if (rc) {
                    errcde = rc;
                    il_joblog( "Thread not started - ensure ALWMLTTHD(*YES) on job: %d - %s" , (int) errcde, strerror((int) errcde));
                    exit(0);
                }    
                break;
            case TM_JOB:
                rc = pipe(pipe_fdmap);
                if (rc == -1) {
                    perror("error in pipe");
                    exit(3);
                }            
                rc = write(pipe_fdmap[1], &client, sizeof(client));
                spawn_argv[0]  = NULL;
                putenv("I_ISWORKER=true");
                spawn_fdmap[0] = pipe_fdmap[0];
                spawn_fdmap[1] = clientSocket;
                memset(&inherit, 0, sizeof(inherit));
                inherit.flags = SPAWN_SETPJ_NP + SPAWN_SETTHREAD_NP + SPAWN_SETLOGJOBMSGABN_NP;
                rc = spawn(vc2str(&pConfig->workerProgram), 2, spawn_fdmap, &inherit, spawn_argv, FCGX_getEnv());
                if (rc == -1) {
                    il_joblog( "Spawn error: %d - %s" , (int) errno, strerror((int) errno));
                    exit(0);
                }   
                close(clientSocket);
                close(pipe_fdmap[0]);
                close(pipe_fdmap[1]);
                Qp0zDltEnv("I_ISWORKER");
                break;
            default:
                il_joblog ("Invalid threading mode %d" , pConfig->threadingMode);
                exit(-1);
        }
    }
}

void addCertificateDetails(gsk_handle * sslHandle, void * tlsCertNode, GSK_CERT_ID certificateType) {
    // All certificate data is returned in ASCII CCSID 850.
    PXLATEDESC a2e = XlateXdOpen(850, 0);

    gsk_cert_data_elem *certElements;
    int certElementCount = 0;
    int rc;
    PUCHAR certInfoKey;
    char certInfoValue[1024];

    rc = gsk_attribute_get_cert_info (
            *sslHandle,
            certificateType,
            &certElements,
            &certElementCount);

    if (rc == GSK_OK) {
        // typedef struct gsk_cert_data_elem_t {
        //     GSK_CERT_DATA_ID cert_data_id;
        //     char *cert_data_p;
        //     int cert_data_l;
        // } gsk_cert_data_elem;


        for (int i = 0; i < certElementCount; i++) {
            rc = XlateXdBuf(a2e , certInfoValue, certElements[i].cert_data_p , certElements[i].cert_data_l);
            if (rc >= sizeof(certInfoValue)) certInfoValue[1023] = '\0';
            else if (rc > 0) certInfoValue[rc] = '\0';
            else certInfoValue[0] = '\0';

            certInfoKey = NULL;

            switch(certElements[i].cert_data_id) {
                case 601:
                    certInfoKey = "body_base64";
                    break;
                case 602:
                    certInfoKey = "serial_number";
                    break;
                case 610:
                    certInfoKey = "common_name";
                    break;
                case 611:
                    certInfoKey = "locality";
                    break;
                case 612:
                    certInfoKey = "state_or_province";
                    break;
                case 613:
                    certInfoKey = "country";
                    break;
                case 614:
                    certInfoKey = "org";
                    break;
                case 615:
                    certInfoKey = "org_unit";
                    break;
                case 616:
                    certInfoKey = "dn_printable";
                    break;
                case 618:
                    certInfoKey = "postal_code";
                    break;
                case 619:
                    certInfoKey = "email";
                    break;
                case 650:
                    certInfoKey = "issuer_common_name";
                    break;
                case 651:
                    certInfoKey = "issuer_locality";
                    break;
                case 652:
                    certInfoKey = "issuer_state_or_province";
                    break;
                case 653:
                    certInfoKey = "issuer_country";
                    break;
                case 654:
                    certInfoKey = "issuer_org";
                    break;
                case 655:
                    certInfoKey = "issuer_org_unit";
                    break;
                case 656:
                    certInfoKey = "issuer_dn_printable";
                    break;
                case 658:
                    certInfoKey = "issuer_postal_code";
                    break;
                case 659:
                    certInfoKey = "issuer_email";
                    break;
                case 660:
                    certInfoKey = "version";
                    break;
                case 661:
                    certInfoKey = "signature_algorithm";
                    break;
                case 662:
                    certInfoKey = "valid_from";
                    break;
                case 663:
                    certInfoKey = "valid_to";
                    break;
                case 664:
                    certInfoKey = "public_key_algorithm";
                    break;
                case 665:
                    certInfoKey = "public_key";
                    break;
                case 666:
                    certInfoKey = "public_key_size";
                    break;
                case 667:
                    certInfoKey = "fingerprint_algorithm";
                    break;
                case 668:
                    certInfoKey = "fingerprint";
                    break;
                case 669:
                    certInfoKey = "issuer_uniqueid";
                    break;
                case 670:
                    certInfoKey = "subject_uniqueid";
                    break;
                case 671:
                    certInfoKey = "key_usage";
                    break;
                case 672:
                    certInfoKey = "subject_alternative_name_rfc822name";
                    break;
                case 673:
                    certInfoKey = "subject_alternative_name_dnsname";
                    break;
                case 674:
                    certInfoKey = "subject_alternative_name_directoryname";
                    break;
                case 675:
                    certInfoKey = "subject_alternative_name_uri";
                    break;
                case 676:
                    certInfoKey = "subject_alternative_name_ipaddress";
                    break;
                case 677:
                    certInfoKey = "certificate_policy_policyidentifier";
                    break;
                case 678:
                    certInfoKey = "basic_constraints_ca";
                    break;
                case 679:
                    certInfoKey = "basic_constraints_path_length_constraint";
                    break;
                case 680:
                    certInfoKey = "crl_distribution_points_distributionpointname";
                    break;
                case 681:
                    certInfoKey = "valid_from_ex";
                    break;
                case 682:
                    certInfoKey = "valid_to_ex";
                    break;
                case 683:
                    certInfoKey = "fingerprint_sha1";
                    break;
                case 684:
                    certInfoKey = "fingerprint_sha256";
                    break;
                case 685:
                    certInfoKey = "extendedkeyusage_identifier";
                    break;
                case 688:
                    certInfoKey = "aia_access_location";
                    break;
            }

            if (certInfoKey) jx_SetStrByName (tlsCertNode, certInfoKey, certInfoValue);
        }

    } else {
        log_gskit_error("gsk_attribute_get_cert_info", rc);
    }

    XlateXdClose(a2e);
}

void addClientCertificateValidationResult(gsk_handle * sslHandle, void * tlsCertNode) {
    int value = 0;
    int rc = gsk_attribute_get_numeric_value(*sslHandle, GSK_CERTIFICATE_VALIDATION_CODE, &value);
    if (rc == GSK_OK)
        jx_SetIntByName(tlsCertNode , "validationcode", value);
    else 
        log_gskit_error("Get client certificate validation code", rc);
}

BOOL isSecure(PCONFIG config) {
    BOOL secured = config->certificateFile.Length > 0;
    return secured;
}

void log_gskit_error(const char * msg, int rc) {
    const char* gskmsg = gsk_strerror(rc);
    il_joblog("%s failed with rc=%d. %s", msg, rc, gskmsg );
}

int setupGskitEnvironment(PCONFIG pConfig) {
    int rc;

    // Create GSKit environment
    rc = gsk_environment_open(&(pConfig->envHandle));
    if (rc != GSK_OK) {
        il_joblog("GSKit open env failed. Error id: %d", rc);
        return -1;
    }

    // Set key database file
    rc = gsk_attribute_set_buffer(pConfig->envHandle, GSK_KEYRING_FILE, pConfig->certificateFile.String, pConfig->certificateFile.Length);
    if (rc != GSK_OK) {
        log_gskit_error("gsk_attribute_set_buffer GSK_KEYRING_FILE", rc);
        return -1;
    }

    // Set key database password if supplied 
    // else go with having authority the the keystore 
    if ( pConfig->certificatePassword.Length > 0) {
        rc = gsk_attribute_set_buffer(pConfig->envHandle, GSK_KEYRING_PW, pConfig->certificatePassword.String, pConfig->certificatePassword.Length);
        if (rc != GSK_OK) {
            log_gskit_error("gsk_attribute_set_buffer GSK_KEYRING_PW", rc);
            return -1;
        }
    }

    // Test explicitly for 1: programs compiled against an older il_config
    // have a blank (x'40') in this byte, which must not enable lax mode
    if (pConfig->tlsLaxMode == 1) {
        // Lax mode: enable older TLS versions for compatibility
        // Note: self-signed server certs need no server-side setting; for mTLS with
        // self-signed client certs, set clientAuthMode = CLIENT_AUTH_MODE_PASSTHRU instead
        // GSK_PROTOCOL_TLSV1 takes its own values (GSK_PROTOCOL_TLSV1_ON, 518) - GSK_TRUE is
        // rc 703 "enumeration not valid"; TLSV11 and later take GSK_TRUE
        rc = gsk_attribute_set_enum(pConfig->envHandle, GSK_PROTOCOL_TLSV1, GSK_PROTOCOL_TLSV1_ON);
        if (rc != GSK_OK) log_gskit_error("gsk_attribute_set_enum TLS 1.0", rc);
        rc = gsk_attribute_set_enum(pConfig->envHandle, GSK_PROTOCOL_TLSV11, GSK_TRUE);
        if (rc != GSK_OK) log_gskit_error("gsk_attribute_set_enum TLS 1.1", rc);
    }
    
    rc = gsk_attribute_set_enum(pConfig->envHandle, GSK_PROTOCOL_TLSV12, GSK_TRUE);
    if (rc != GSK_OK) {
        log_gskit_error("gsk_attribute_set_enum TLS 1.2", rc);
        return -1;
    }
    // TLS 1.3 is optional - not available on all releases / QSSLPCL settings
    rc = gsk_attribute_set_enum(pConfig->envHandle, GSK_PROTOCOL_TLSV13, GSK_TRUE);
    if (rc != GSK_OK) {
        log_gskit_error("gsk_attribute_set_enum TLS 1.3 (continuing without TLS 1.3)", rc);
    }

    // Initialize the environment
    rc = gsk_environment_init(pConfig->envHandle);
    if (rc != GSK_OK) {
        log_gskit_error("gsk_environment_init", rc);
        return -1;
    }

    return 0;
}

int setupSecureSocket(PCONFIG pConfig, int clientSocket) {
    int rc;
     
    // Create secure socket handle
    rc = gsk_secure_soc_open(pConfig->envHandle, &(pConfig->sessionHandle));
    if (rc != GSK_OK) {
        log_gskit_error("gsk_secure_soc_open", rc);
        return -1;
       }
        
       // Associate socket with SSL handle
       rc = gsk_attribute_set_numeric_value(pConfig->sessionHandle, GSK_FD, clientSocket);
       if (rc != GSK_OK) {
           log_gskit_error("gsk_attribute_set_numeric_value GSK_FD", rc);
           return -1;
       }
        
    // Set as server socket
    GSK_ENUM_ID sessionType = clientAuthMode(pConfig) != CLIENT_AUTH_MODE_NONE ? GSK_SERVER_SESSION_WITH_CL_AUTH  : GSK_SERVER_SESSION;
    rc = gsk_attribute_set_enum(pConfig->sessionHandle, GSK_SESSION_TYPE, sessionType);
    if (rc != GSK_OK) {
        log_gskit_error("gsk_attribute_set_enum GSK_SESSION_TYPE", rc);
        return -1;
    }

    if (clientAuthMode(pConfig) != CLIENT_AUTH_MODE_NONE) {
        GSK_ENUM_ID authType = clientAuthMode(pConfig) == CLIENT_AUTH_MODE_PASSTHRU ? GSK_CLIENT_AUTH_PASSTHRU : GSK_IBMI_CLIENT_AUTH_REQUIRED;

        gsk_attribute_set_enum(pConfig->sessionHandle, GSK_CLIENT_AUTH_TYPE , authType );
        if (rc != GSK_OK) {
        log_gskit_error("gsk_attribute_set_enum GSK_CLIENT_AUTH_TYPE", rc);
            return -1;
        }
    }

    // Initialize secure session
    rc = gsk_secure_soc_init(pConfig->sessionHandle);
    if (rc != GSK_OK) {
        log_gskit_error("gsk_secure_soc_init", rc);
        return -1;
    }

    return 0;
}