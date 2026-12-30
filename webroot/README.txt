APUE UNIX Chat + File Server

This file is served by the synchronous HTTP file service on port 9001.
The response body is transferred with sendfile(2), i.e. zero-copy from the
kernel page cache to the socket.  Try:

    curl http://127.0.0.1:9001/README.txt

The chat service listens on port 9000 by default.
