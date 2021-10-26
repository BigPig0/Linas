#pragma once
#include "uv.h"
#include <string>
#include <list>
#include <stdint.h>

using namespace std;

enum MEDIA_TYPE {
    MEDIA_TYPE_UNKNOWN = 0,
    MEDIA_TYPE_IMAGE,
    MEDIA_TYPE_VIDEO
};

/** 文件信息 */
struct PhotoFileInfo {
    string       name;    //文件名
    time_t       modifyTime; //最后修改时间
    uint64_t     size;  //文件大小
    //文件签名解析
    string       type;    //文件类型
    MEDIA_TYPE   mediaType; //种类
    //exif解析
    time_t       exifTime; //图片拍摄时间
    double       latitude; //图片拍摄地点
    double       longitude;

    uv_fs_t      openReq;
    uv_fs_t      readReq;
    uv_fs_t      closeReq;
    char         buff[1024];
    int          nread;

    PhotoFileInfo():size(0),mediaType(MEDIA_TYPE_UNKNOWN),exifTime(0),latitude(0.0),longitude(0.0){}
};

class CPhoto
{
public:
    CPhoto();
    ~CPhoto();

    /**
     * 加载配置进行初始化
     */
    void Init();

    /**
     * 扫描指定目录下的文件,将图片视频存入相册
     */
    void ScanDir();

private:
    void parseFileSignature(PhotoFileInfo *pfi);

private:
    uint32_t    m_nScanTask;
    string      m_strScanDir;  //扫描路径
    string      m_strPhotoDir; //相册路径
};

extern CPhoto g_photo;