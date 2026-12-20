/*----------------------------------------------*/
/* TJpgDec System Configurations R0.03          */
/* (shred OS: RGB888 out, scaling, fastest)     */
/*----------------------------------------------*/

#define JD_SZBUF        4096    /* Size of stream input buffer */
#define JD_FORMAT       0       /* 0: RGB888 (24-bit/pix) */
#define JD_USE_SCALE    1       /* 1/2, 1/4, 1/8 while decoding: big photos go much faster */
#define JD_TBLCLIP      1       /* table saturation: a bit faster (1 KB of code) */
#define JD_FASTDECODE   2       /* table Huffman decoding (workspace ~9.6 KB, from shredx's pool) */

/* Workspace: the tables (about 9.6 KB with JD_FASTDECODE 2) plus the input
   buffer (JD_SZBUF); some to spare */
#define TJPGD_WORKSPACE_SIZE (9644 + JD_SZBUF + 1024)
