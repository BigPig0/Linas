package com.linas.client.ui.files

/**
 * 解析收藏标签输入：英文/中文逗号、顿号或换行分隔；去首尾空白、去空项、去重保序。
 * 服务端限制：标签不能包含英文逗号且长度 ≤ 64、一次最多 32 个，这里提前过滤。
 */
fun parseFileTags(raw: String): List<String> {
    val out = LinkedHashSet<String>()
    for (part in raw.split(',', '，', '、', '\n')) {
        val tag = part.trim()
        if (tag.isEmpty() || tag.length > 64) continue
        out.add(tag)
    }
    return out.take(32)
}
