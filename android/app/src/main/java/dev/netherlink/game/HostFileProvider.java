package dev.netherlink.game;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.Uri;
import android.util.Log;

/**
 * 占位 provider：dev 版用 androidx FileProvider.getUriForFile 生成 URI 时，只需要
 * 本应用在 Manifest 中声明 ${applicationId}.provider 及其 FILE_PROVIDER_PATHS meta-data。
 * androidx 的 FileProvider 类不在宿主的类加载器里，所以这里用平台 ContentProvider 占位。
 * M0 不对外提供文件内容；需要时（例如分享截图）再实现真正的读取。
 */
public final class HostFileProvider extends ContentProvider {
    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] args, String sortOrder) {
        Log.w(Bootstrap.TAG, "HostFileProvider.query not supported: " + uri);
        return null;
    }

    @Override
    public String getType(Uri uri) {
        return null;
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] args) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] args) {
        return 0;
    }
}
