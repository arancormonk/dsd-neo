// SPDX-License-Identifier: GPL-3.0-or-later
package androidx.annotation

// Which API level a condition proves and which a function needs; only Android lint reads them.
@Target(AnnotationTarget.PROPERTY_GETTER, AnnotationTarget.FUNCTION, AnnotationTarget.FIELD)
@Retention(AnnotationRetention.BINARY)
annotation class ChecksSdkIntAtLeast(val api: Int)

@Target(AnnotationTarget.CLASS, AnnotationTarget.FUNCTION)
@Retention(AnnotationRetention.BINARY)
annotation class RequiresApi(val value: Int)
