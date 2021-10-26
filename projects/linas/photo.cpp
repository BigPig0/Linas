#include "util.h"
#include "utilc.h"
#include "photo.h"
#include "exif.h"
#include "uvm.h"
#include <regex>

using namespace util;

extern uvm_t        *g_uvm;

struct FileSignatureType {
    const char *sinature;
    int length; //签名长度
    string type;
    MEDIA_TYPE mediaType;
};

FileSignatureType _fileSignature[] = {
    //图片
    {"\x89\x50\x4E\x47", 4, "png", MEDIA_TYPE_IMAGE},
    {"\x49\x49\x2A\x00", 4, "tif", MEDIA_TYPE_IMAGE},
    //视频
    {"\x12\x23\x34\x45", 4, "avi", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x14\x66\x74\x79\x70\x71\x74\x20\x20", 12, "mov", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x1C\x66\x74\x79\x70\x4D\x53\x4E\x56\x01\x29\x00\x46\x4D\x53\x4E\x56\x6D\x70\x34\x32", 24, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x1C\x66\x74\x79\x70\x6D\x70\x34\x32", 12, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x14\x66\x74\x79\x70\x6D\x70\x34\x32", 12, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x14\x66\x74\x79\x70\x69\x73\x6F\x6D", 12, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x1C\x66\x74\x79\x70\x69\x73\x6F\x6D", 12, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x18\x66\x74\x79\x70\x69\x73\x6F\x6D", 12, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x20\x66\x74\x79\x70\x69\x73\x6F\x6D", 12, "mp4", MEDIA_TYPE_VIDEO},
    {"\x00\x00\x00\x18\x66\x74\x79\x70\x33\x67\x70", 11, "mp4", MEDIA_TYPE_VIDEO},
};
CPhoto g_photo;

static bool checkJpg(char* data) {
    if(data[0]=='\xFF' && data[1]=='\xD8' && data[2]=='\xFF' &&(
        data[3] == '\xFE' || data[3] == '\xE0' || data[3] == '\xE1' || data[3] == 0))
        return true;
    return false;
}

static bool checkBmp(char *data) {
    if(data[0]=='\x42' && data[1]=='\x4D' && data[6]==0 && data[7]==0 && data[8]==0 && data[9]==0)
        return true;
    return false;
}

static bool checkAvi(char* data){
    if(data[0]=='\x52' && data[1]=='\x49' && data[2]=='\x46' && data[3]=='\x46' && 
        data[8]=='\x41' && data[9]=='\x56' && data[10]=='\x49')
        return true;
    return false;
}

static bool checkMpeg(char* data){
    if(data[0]==0 && data[1]==0 && data[2]==1 && data[3] >= '\xB0' && data[4] <= '\xBF')
        return true;
    return false;
}

void CPhoto::parseFileSignature(PhotoFileInfo *pfi) {
    m_nScanTask++;
    //读取一段内容, 比较文件签名
    pfi->openReq.data = pfi;
    uv_fs_open(uv_default_loop(), &pfi->openReq, (m_strScanDir+"/"+pfi->name).c_str(), O_RDONLY, O_BINARY, [](uv_fs_t* req){
        PhotoFileInfo *pfi = (PhotoFileInfo *)req->data;
        if (req->result >= 0) {
            uv_buf_t iov = uv_buf_init(pfi->buff, 1024-1);
            memset(pfi->buff, 0, 1024);
            pfi->readReq.data = pfi;
            uv_fs_read(uv_default_loop(), &pfi->readReq, req->result, &iov, 1, -1, [](uv_fs_t* req){
                PhotoFileInfo *pfi = (PhotoFileInfo *)req->data;
                pfi->nread = req->result;
                uv_fs_close(uv_default_loop(), &pfi->closeReq, pfi->openReq.result, NULL);
                uv_fs_req_cleanup(&pfi->closeReq);
                uv_fs_req_cleanup(&pfi->readReq);
                uv_fs_req_cleanup(&pfi->openReq);

                if (pfi->nread > 0) {
                    //读取到文件内容, 解析文件签名
                    do{
                        if(checkJpg(pfi->buff)) {
                            pfi->mediaType = MEDIA_TYPE_IMAGE;
                            pfi->type      = "jpg";
                            break;
                        }
                        if(checkBmp(pfi->buff)) {
                            pfi->mediaType = MEDIA_TYPE_IMAGE;
                            pfi->type      = "bmp";
                            break;
                        }
                        if(checkAvi(pfi->buff)) {
                            pfi->mediaType = MEDIA_TYPE_VIDEO;
                            pfi->type      = "avi";
                            break;
                        }
                        if(checkMpeg(pfi->buff)) {
                            pfi->mediaType = MEDIA_TYPE_VIDEO;
                            pfi->type      = "mpeg";
                            break;
                        }
                        int sigNum = sizeof(_fileSignature)/sizeof(_fileSignature[0]);
                        std::string input(pfi->buff, req->result);
                        std::smatch match;
                        for(int i=0; i<sigNum; i++) {
                            if (!memcmp(pfi->buff, _fileSignature[i].sinature, _fileSignature[i].length)){
                                pfi->mediaType = _fileSignature[i].mediaType;
                                pfi->type      = _fileSignature[i].type;
                                break;
                            }
                        }
                    }while(false);
                    
                    log_debug("root", "%d %s %s", pfi->mediaType, pfi->name.c_str(), pfi->type.c_str());

                    //解析图片的exif信息
                    if(pfi->type == "jpg" || pfi->type == "tiff") {
                        easyexif::EXIFInfo exif;
                        int ret = exif.parseFrom((const unsigned char *)pfi->buff, pfi->nread);
                        if(PARSE_EXIF_SUCCESS == ret) {

                        }
                    }
                }
                
                g_photo.m_nScanTask--;
            });

        } else {
            //打开文件失败
            g_photo.m_nScanTask--;
            log_error("root", "error opening file: %s", uv_strerror((int)req->result));
        }

    });

    
}

CPhoto::CPhoto()
    : m_nScanTask(0)
{

}

CPhoto::~CPhoto()
{

}

void CPhoto::Init()
{
    m_strScanDir = Settings::getValue("Photo", "scanDir", "./");
    m_strPhotoDir = Settings::getValue("Photo", "photoDir", "./");
}

void CPhoto::ScanDir()
{
    if(m_nScanTask)
        return;
    log_debug("root","ScanDir task");
    uvm_fs_scanpath(g_uvm, m_strScanDir.c_str(), [](uvm_t *uvtool, fileinfo_linked_list_t *files, void *data){
        for(fileinfo_linked_list_node_t *tmp = files->head; tmp != NULL; tmp = tmp->next) {
            //log_debug("root", "%d %s",tmp->type, util_string_c_str(tmp->name));
            if(tmp->type == UV_DIRENT_FILE) {
                PhotoFileInfo *f = new PhotoFileInfo;
                f->name = util_string_c_str(tmp->name);
                f->modifyTime = tmp->mtime;
                f->size = tmp->size;

                //解析文件签名
                g_photo.parseFileSignature(f);
            }
        }
    }, NULL);
}