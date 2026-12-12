// 版本统一锁在根工程，模块里只引用插件 id。
// 基线：AGP 8.7.3 / Gradle 8.9 / Kotlin 2.0.21（均已在 Maven 仓库核实存在）。
plugins {
    id("com.android.application") version "8.7.3" apply false
    id("com.android.library") version "8.7.3" apply false
    id("org.jetbrains.kotlin.android") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.serialization") version "2.0.21" apply false
}
