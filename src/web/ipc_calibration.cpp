#include "web/ipc.hpp"
#include "web/ipc_internal.hpp"

#include "base/json.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"
#include "params/calibration.hpp"

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#endif

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace fgb::web {

using json::JsonWriter;
using namespace detail;

void IpcServer::build_calibration(std::string& out) {
    out.clear();
    const params::CalibrationProfile profile =
        ctx_.calib != nullptr ? ctx_.calib->profile() : params::CalibrationProfile{};
    const bool available = ctx_.calib != nullptr;

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("calibration");
    writer.key("available").boolean(available);
    writer.key("path").str(path_to_utf8(ctx_.calib_path));
    // 默认"启动档案"的路径；「默认存档」那份内容自己的文件另有其址，
    // 见 calibration_profiles 的 default_path（ADR-0054）
    writer.key("default_path").str(path_to_utf8(params::default_calibration_path()));
    // dirty 是"内存里的档案和磁盘上的不一样"：界面据此决定要不要提示未保存
    writer.key("dirty").boolean(available && profile != saved_profile_);
    writer.key("loaded").boolean(calib_loaded_);
    writer.key("active").integer(static_cast<long long>(profile.active_shape_count()));

    writer.key("shapes").arr_begin();
    for (std::size_t i = 0; i < kShapeCount; ++i) {
        const params::ShapeRange& range = profile.shapes[i];
        writer.obj_begin();
        writer.key("name").str(shape_name(static_cast<Shape>(i)));
        writer.key("lo").num(static_cast<double>(range.lo), 4);
        writer.key("hi").num(static_cast<double>(range.hi), 4);
        writer.key("active").boolean(range.active);
        // 曲线只给文字形式 + 阈值：界面据此画缩略图和选中态，不需要理解枚举值
        writer.key("curve").str(params::curve_to_text(range.curve));
        writer.key("curve_param").num(static_cast<double>(range.curve_param), 3);
        writer.obj_end();
    }
    writer.arr_end();

    // 自定义曲线槽。空槽给空串，界面按槽号索引，不用再猜"这一条是不是存在"。
    writer.key("curves").arr_begin();
    for (const params::CurveShape& curve : profile.custom_curves) {
        if (curve.count < 2) {
            writer.str("");
            continue;
        }
        std::string line;
        for (std::size_t p = 0; p < curve.count; ++p) {
            if (p != 0) {
                line += ' ';
            }
            char point[32];
            std::snprintf(point, sizeof(point), "%.3f,%.3f",
                          static_cast<double>(curve.points[p].x),
                          static_cast<double>(curve.points[p].y));
            line += point;
        }
        writer.str(line);
    }
    writer.arr_end();

    writer.key("eye").obj_begin();
    writer.key("active").boolean(profile.has_eye);
    writer.key("gain_x").num(static_cast<double>(profile.eye_gain_x), 3);
    writer.key("gain_y").num(static_cast<double>(profile.eye_gain_y), 3);
    writer.key("center_x").num(static_cast<double>(profile.eye_center_x), 3);
    writer.key("center_y").num(static_cast<double>(profile.eye_center_y), 3);
    // 眼睑两项：不依赖 has_eye（视线校准开关），只调它们也能立刻见效
    writer.key("eyelid_gain").num(static_cast<double>(profile.eyelid_gain), 3);
    writer.key("eyelid_lo").num(static_cast<double>(profile.eyelid_lo), 3);
    writer.key("eyelid_sep").num(static_cast<double>(profile.eyelid_sep), 2);
    writer.obj_end();

    writer.key("linkages").obj_begin();
    for (const params::LinkageSpec& spec : params::linkage_specs()) {
        writer.key(spec.key).boolean(profile.*(spec.member));
    }
    writer.obj_end();

    writer.obj_end();
}

// 命名校准存档清单。刻意不给 active：校准是 88 条滑杆实时改的，任何一次拖动都会
// 让"当前等于某个存档"失效，而为了这个字段每帧重读所有存档并不值得；界面按选中项操作即可。
// 给的是 selected：上次在下拉里选中哪一份（存在 settings.ini 里）。它不是"当前内容等于谁"，
// 只是"这个文件是保存目标"——用户重开软件时下拉应该停在它上面，而不是弹回默认存档。
void IpcServer::build_calibration_profiles(std::string& out) const {
    out.clear();
    std::vector<params::CalibrationArchive> archives;
    std::string error;
    if (!ctx_.calib_archives_dir.empty()) {
        params::list_calibration_archives(ctx_.calib_archives_dir, archives, error);
    } else {
        error = "存档目录不可用";
    }

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("calibration_profiles");
    writer.key("available").boolean(!ctx_.calib_archives_dir.empty());
    writer.key("dir").str(path_to_utf8(ctx_.calib_archives_dir));
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    writer.key("profiles").arr_begin();
    for (const params::CalibrationArchive& archive : archives) {
        writer.str(archive.name);
    }
    writer.arr_end();
    // 上次选中的存档（settings.ini 里记着）：界面首次打开时按下拉停在这一项。
    // 只在清单里确实存在时才认，存档被外部删掉后不该再指着一个不存在的名字。
    std::string selected;
    for (const params::CalibrationArchive& archive : archives) {
        if (archive.name == ctx_.settings.calibration_archive) {
            selected = archive.name;
            break;
        }
    }
    writer.key("selected").str(selected);
    // 与 profiles 同序：界面要在路径那一行显示"当前选中的是哪个文件"
    writer.key("paths").arr_begin();
    for (const params::CalibrationArchive& archive : archives) {
        writer.str(path_to_utf8(archive.path));
    }
    writer.arr_end();
    // 「默认存档」的落点（ADR-0054）：calibration.ini 是启动镜像，应用命名存档会被覆盖，
    // 默认存档本身存在这份文件里。界面选中「默认存档」时路径行显示它。
    writer.key("default_path").str(path_to_utf8(calib_default_slot()));
    writer.obj_end();
}

void IpcServer::broadcast_calibration_profiles() {
    std::string message;
    build_calibration_profiles(message);
    server_.broadcast(message);
}


void IpcServer::broadcast_calibration() {
    std::string message;
    build_calibration(message);
    server_.broadcast(message);
}


void IpcServer::remember_cal_archive(const std::string& name) {
    if (ctx_.settings.calibration_archive == name) {
        return;
    }
    ctx_.settings.calibration_archive = name;
    const std::string error           = persist_settings();
    if (!error.empty()) {
        FGB_WARN(kTag, "校准存档选择未能写入设置文件：%s", error.c_str());
    }
}

// 「默认存档」这份存档自己的文件（ADR-0054）。calib_path 为空（极简测试环境）时
// 返回空路径，调用方本来就都在 calib_path 非空的分支里。
std::filesystem::path IpcServer::calib_default_slot() const {
    return params::calibration_default_slot_path(ctx_.calib_path);
}

// 升级/首次运行：除 calibration.ini 之外没有默认存档槽，而 calibration.ini 里放的就是
// 用户眼里的默认存档（旧版本没有独立槽位），原样抄一份过去，别让人一升级就少一套调校。
// 已经存在就不动：槽位是默认存档唯一的权威副本，启动时覆盖等于每次重启都回滚。
void IpcServer::seed_calib_default_slot() {
    if (ctx_.calib_path.empty()) {
        return;
    }
    const std::filesystem::path slot = calib_default_slot();
    if (slot.empty()) {
        return;
    }
    std::error_code ec;
    if (std::filesystem::exists(slot, ec)) {
        return;
    }
    params::CalibrationProfile profile;
    if (!params::load_profile(ctx_.calib_path, profile)) {
        // calibration.ini 都读不出来时把内存里这套写过去：面板模式装的 applier
        // 至少有一份全透传的档案，槽位有文件比空着好（空着会被当成"没保存过"）
        if (ctx_.calib == nullptr) {
            return;
        }
        profile = ctx_.calib->profile();
    }
    std::string error;
    if (!params::save_profile_atomic(slot, profile, error)) {
        FGB_WARN(kTag, "默认存档槽创建失败：%s", error.c_str());
        return;
    }
    FGB_INFO(kTag, "默认存档槽已就位：%s", path_to_utf8(slot).c_str());
}

// 把「默认存档」读回内存（读的是它自己的槽位，不是 calibration.ini——后者可能刚被
// 某份命名存档覆盖过），并把启动镜像同步成同一套：只改内存不写镜像，这次切换就活不过重启。
// 调用方负责置 calibration_changed / ok / ack_message。
bool IpcServer::apply_calib_default_slot(std::string& error) {
    error.clear();
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (ctx_.calib_path.empty()) {
        error = "no calibration path";
        return false;
    }
    const std::filesystem::path slot = calib_default_slot();
    params::CalibrationProfile profile;
    if (!params::load_profile(slot, profile)) {
        error = "读取失败：" + path_to_utf8(slot);
        return false;
    }
    std::string save_error;
    if (!params::save_profile_atomic(ctx_.calib_path, profile, save_error)) {
        error = save_error;
        return false;
    }
    ctx_.calib->set_profile(profile);
    saved_profile_ = profile;
    calib_loaded_  = true;
    return true;
}

// 保存的唯一实现：手动「保存」、页面自动保存、退出兜底都走这里，免得三处各写一遍
// "先写存档再写镜像"（ADR-0054 的顺序要求）。selected_name 为空 = 默认存档槽。
bool IpcServer::save_calibration_now(const std::string& selected_name, bool rotate_backup,
                                     std::string& error) {
    error.clear();
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (ctx_.calib_path.empty()) {
        error = "no calibration path";
        return false;
    }
    const params::CalibrationProfile profile = ctx_.calib->profile();

    if (!selected_name.empty()) {
        // 存到一份已经不存在的存档上等于凭空把它复活（删掉的东西过一会儿自己回来了），
        // 所以先确认它还在。自动保存是"顺手"发生的，更不能悄悄造文件。
        std::vector<params::CalibrationArchive> archives;
        std::string list_error;
        if (!params::list_calibration_archives(ctx_.calib_archives_dir, archives, list_error)) {
            error = list_error;
            return false;
        }
        bool exists = false;
        for (const params::CalibrationArchive& archive : archives) {
            exists = exists || archive.name == selected_name;
        }
        if (!exists) {
            error = "存档不存在：" + selected_name;
            return false;
        }
        if (!params::save_calibration_archive(ctx_.calib_archives_dir, selected_name, profile,
                                              error, rotate_backup)) {
            return false;
        }
    } else if (!params::save_profile_atomic(calib_default_slot(), profile, error, {},
                                            rotate_backup)) {
        return false;
    }

    // 启动镜像：引擎下次启动读的是它，不跟过去这次保存就活不过重启
    if (!params::save_profile_atomic(ctx_.calib_path, profile, error, {}, rotate_backup)) {
        return false;
    }
    saved_profile_ = profile;
    calib_loaded_  = true;
    return true;
}

// 退出兜底（ADR-0055）。关窗就会释放 WebView2，页面那条"自动保存"不一定来得及发；
// 引擎退出前这一把是"编辑不会白做"的最后一道保险。没有改动就不写盘。
void IpcServer::flush_calibration() {
    if (ctx_.calib == nullptr || ctx_.calib_path.empty()) {
        return;
    }
    if (ctx_.calib->profile() == saved_profile_) {
        return;
    }
    const std::string& name = ctx_.settings.calibration_archive;
    std::string error;
    if (!save_calibration_now(name, /*rotate_backup=*/false, error)) {
        // 存不进去（磁盘满/只读/存档被删）不该把退出卡住，但用户得知道改动没落盘
        FGB_WARN(kTag, "退出前自动保存校准失败：%s", error.c_str());
        return;
    }
    FGB_INFO(kTag, "退出前已保存校准：%s",
             name.empty() ? path_to_utf8(calib_default_slot()).c_str() : name.c_str());
}


// ---- 校准档案导入 / 导出（ADR-0050）----
//
// 【为什么也要走系统对话框】
// 校准档案是用户要拿去备份、发给别人的文件，"导出到应用数据目录再让你自己去拷"
// 等于把一半活儿丢回给用户。页面也拿不到文件系统（http 源 + WebView2），
// 所以对话框由引擎这一侧弹，和模块安装包选择用同一条路子。
//
// 【为什么导出用原子写】
// 用户可以挑一个已有文件覆盖。写一半被杀掉就同时毁掉旧文件和新文件，
// save_profile_atomic 的 tmp→bak→replace 是现成的、踩过的坑都在里面。
void IpcServer::start_calibration_dialog(bool save, const std::string& suggested_name,
                                         const std::string& profile_name) {
    auto state          = std::make_shared<FileDialogState>();
    state->save         = save;
    state->profile_name = profile_name;
    calib_dialog_       = state;
#ifdef _WIN32
    std::thread([state, suggested_name] {
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file[MAX_PATH]{};
        if (!suggested_name.empty()) {
            ::MultiByteToWideChar(CP_UTF8, 0, suggested_name.c_str(), -1, file, MAX_PATH);
        }
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner   = ::GetForegroundWindow();
        dialog.lpstrFilter = L"校准档案 (*.ini)\0*.ini\0所有文件 (*.*)\0*.*\0\0";
        dialog.lpstrFile   = file;
        dialog.nMaxFile    = MAX_PATH;
        dialog.lpstrDefExt = L"ini";
        dialog.lpstrTitle  = state->save ? L"导出校准" : L"导入校准";
        dialog.Flags = state->save
                           ? (OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR)
                           : (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR);
        const BOOL picked =
            state->save ? ::GetSaveFileNameW(&dialog) : ::GetOpenFileNameW(&dialog);
        if (picked == TRUE) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->path = wide_to_utf8(file);
            state->ready.store(true);
        }
        state->running.store(false);
        ::CoUninitialize();
    }).detach();
#else
    // 其它平台没有对应对话框：直接当作"用户取消"，界面不会停在等待状态
    state->running.store(false);
#endif
}

void IpcServer::poll_calibration_dialog() {
    if (!calib_dialog_ || calib_dialog_->running.load()) {
        return;
    }
    const auto state = calib_dialog_;
    calib_dialog_.reset();
    // 取消：不弹提示。用户主动关掉的对话框，再回一句"已取消"只是噪音。
    if (!state->ready.load()) {
        return;
    }
    std::string path;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        path = state->path;
    }
    if (path.empty()) {
        return;
    }
    finish_calibration_file(state->save, path, state->profile_name);
}

void IpcServer::finish_calibration_file(bool save, const std::string& path,
                                        const std::string& profile_name) {
    std::string error;
    const std::filesystem::path target = config::path_from_utf8(path);
    const bool ok = save ? export_calibration_file(target, profile_name, error)
                         : import_calibration_file(target, profile_name, error);

    // 对话框是异步的，ack 早就回过了，结果只能自己推一条
    std::string message;
    JsonWriter writer{message};
    writer.obj_begin();
    writer.key("type").str("calibration_file");
    writer.key("action").str(save ? "export" : "import");
    writer.key("ok").boolean(ok);
    writer.key("path").str(ok ? path : "");
    if (!profile_name.empty()) {
        writer.key("profile").str(profile_name);
    }
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    writer.obj_end();
    server_.broadcast(message);

    if (ok && save) {
        FGB_INFO(kTag, "校准已导出：%s", path.c_str());
    } else if (ok) {
        broadcast_calibration();
        if (!profile_name.empty()) {
            broadcast_calibration_profiles();
        }
        FGB_INFO(kTag, "校准已导入：%s → %s", path.c_str(),
                 path_to_utf8(ctx_.calib_path).c_str());
    } else {
        FGB_WARN(kTag, "校准%s失败：%s（%s）", save ? "导出" : "导入", path.c_str(),
                 error.c_str());
    }
}

bool IpcServer::export_calibration_file(const std::filesystem::path& target,
                                        const std::string& profile_name, std::string& error) {
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (target.empty()) {
        error = "没有选择文件";
        return false;
    }
    const params::CalibrationProfile profile = ctx_.calib->profile();
    if (!params::save_profile_atomic(target, profile, error, profile_name)) {
        return false;
    }
    return true;
}

bool IpcServer::import_calibration_file(const std::filesystem::path& source,
                                        const std::string& profile_name, std::string& error) {
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (ctx_.calib_path.empty()) {
        error = "no calibration path";
        return false;
    }
    // 文件层面的校验（存在/空/过大/读不懂）都在 params 里，单测直接覆盖那一条
    params::CalibrationProfile loaded;
    if (!params::import_profile_file(source, loaded, error)) {
        return false;
    }

    // 选中存档时，导入等价于"把这套写进该存档并保存"：界面上的存档就是保存目标，
    // 只改内存会让下拉指向的文件与页面显示的内容分叉（同 save_calibration 的理由）。
    if (!profile_name.empty() && !ctx_.calib_archives_dir.empty() &&
        !params::save_calibration_archive(ctx_.calib_archives_dir, profile_name, loaded, error)) {
        return false;
    }
    // 没选命名存档 = 导进「默认存档」：它有自己的槽位（ADR-0054），
    // 只写启动镜像会让这次导入在下次切回默认存档时消失
    if (profile_name.empty() && !params::save_profile_atomic(calib_default_slot(), loaded, error)) {
        return false;
    }
    if (!params::save_profile_atomic(ctx_.calib_path, loaded, error)) {
        return false;
    }

    ctx_.calib->set_profile(loaded);
    saved_profile_ = loaded;
    calib_loaded_  = true;
    // 导入到某份存档 = 这份存档成了保存目标：与「应用存档」同样记住它
    if (!profile_name.empty()) {
        remember_cal_archive(profile_name);
    }
    return true;
}


} // namespace fgb::web
