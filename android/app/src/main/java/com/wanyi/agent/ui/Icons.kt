package com.wanyi.agent.ui

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.path
import androidx.compose.ui.unit.dp

/**
 * The "eyeglasses" SF Symbol iOS uses for the AI glasses; Material Icons has
 * no glasses glyph. Two round lenses, a bridge and short temples, stroked so
 * Icon's tint colours it like any other icon.
 */
val EyeglassesIcon: ImageVector by lazy {
    ImageVector.Builder(
        name = "Eyeglasses",
        defaultWidth = 24.dp,
        defaultHeight = 24.dp,
        viewportWidth = 24f,
        viewportHeight = 24f,
    ).path(
        fill = null,
        stroke = SolidColor(Color.Black),
        strokeLineWidth = 1.8f,
        strokeLineCap = StrokeCap.Round,
        strokeLineJoin = StrokeJoin.Round,
    ) {
        // Left lens: circle of radius 3.6 around (6.6, 13.5).
        moveTo(3.0f, 13.5f)
        arcTo(3.6f, 3.6f, 0f, isMoreThanHalf = true, isPositiveArc = true, x1 = 10.2f, y1 = 13.5f)
        arcTo(3.6f, 3.6f, 0f, isMoreThanHalf = true, isPositiveArc = true, x1 = 3.0f, y1 = 13.5f)
        close()
        // Right lens around (17.4, 13.5).
        moveTo(13.8f, 13.5f)
        arcTo(3.6f, 3.6f, 0f, isMoreThanHalf = true, isPositiveArc = true, x1 = 21.0f, y1 = 13.5f)
        arcTo(3.6f, 3.6f, 0f, isMoreThanHalf = true, isPositiveArc = true, x1 = 13.8f, y1 = 13.5f)
        close()
        // Bridge.
        moveTo(10.2f, 12.6f)
        quadTo(12f, 11.2f, 13.8f, 12.6f)
        // Temples.
        moveTo(3.2f, 12.2f)
        lineTo(4.6f, 7.5f)
        moveTo(20.8f, 12.2f)
        lineTo(19.4f, 7.5f)
    }.build()
}
