package com.androwin.ui.theme

import android.os.Build
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.Typography
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

// ── AndroWIN design system ─────────────────────────────────────────────────
// Deep slate surfaces, boot-green accent, generous rounded shapes — the same
// visual language as the website (site/index.html).

private val DarkColors = darkColorScheme(
    primary = Color(0xFF3DDB84),
    onPrimary = Color(0xFF00391D),
    primaryContainer = Color(0xFF00522F),
    onPrimaryContainer = Color(0xFF5FF8A0),
    secondary = Color(0xFFB6CCB9),
    onSecondary = Color(0xFF20352A),
    secondaryContainer = Color(0xFF2C4437),
    onSecondaryContainer = Color(0xFFD2E9D6),
    tertiary = Color(0xFFA8D5E2),
    onTertiary = Color(0xFF0B3640),
    background = Color(0xFF0B1210),
    onBackground = Color(0xFFE0E3E0),
    surface = Color(0xFF101B17),
    onSurface = Color(0xFFE0E3E0),
    surfaceVariant = Color(0xFF22352C),
    onSurfaceVariant = Color(0xFFBFC9C2),
    surfaceContainer = Color(0xFF14211C),
    surfaceContainerHigh = Color(0xFF1A2922),
    outline = Color(0xFF3A4C42),
    error = Color(0xFFFFB4AB),
    onError = Color(0xFF690005)
)

private val LightColors = lightColorScheme(
    primary = Color(0xFF006D40),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFF5FF8A0),
    onPrimaryContainer = Color(0xFF002112),
    secondary = Color(0xFF4E6355),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFFD2E9D6),
    onSecondaryContainer = Color(0xFF20352A),
    tertiary = Color(0xFF0B6280),
    onTertiary = Color(0xFFFFFFFF),
    background = Color(0xFFF6FBF4),
    onBackground = Color(0xFF181D1A),
    surface = Color(0xFFFFFFFF),
    onSurface = Color(0xFF181D1A),
    surfaceVariant = Color(0xFFDDE5DD),
    onSurfaceVariant = Color(0xFF3F4943),
    surfaceContainer = Color(0xFFEEF4EC),
    surfaceContainerHigh = Color(0xFFE4EDE3),
    outline = Color(0xFFB4C4B8),
    error = Color(0xFFBA1A1A),
    onError = Color(0xFFFFFFFF)
)

private val AppShapes = Shapes(
    extraSmall = RoundedCornerShape(8.dp),
    small = RoundedCornerShape(12.dp),
    medium = RoundedCornerShape(16.dp),
    large = RoundedCornerShape(24.dp),
    extraLarge = RoundedCornerShape(28.dp)
)

private val AppTypography = Typography(
    displaySmall = TextStyle(fontWeight = FontWeight.Bold, fontSize = 34.sp, lineHeight = 40.sp, letterSpacing = (-0.5).sp),
    headlineLarge = TextStyle(fontWeight = FontWeight.Bold, fontSize = 28.sp, lineHeight = 34.sp, letterSpacing = (-0.3).sp),
    headlineMedium = TextStyle(fontWeight = FontWeight.SemiBold, fontSize = 24.sp, lineHeight = 30.sp),
    headlineSmall = TextStyle(fontWeight = FontWeight.SemiBold, fontSize = 20.sp, lineHeight = 26.sp),
    titleLarge = TextStyle(fontWeight = FontWeight.Bold, fontSize = 19.sp, lineHeight = 25.sp),
    titleMedium = TextStyle(fontWeight = FontWeight.SemiBold, fontSize = 16.sp, lineHeight = 22.sp, letterSpacing = 0.1.sp),
    titleSmall = TextStyle(fontWeight = FontWeight.SemiBold, fontSize = 14.sp, lineHeight = 20.sp),
    bodyLarge = TextStyle(fontWeight = FontWeight.Normal, fontSize = 16.sp, lineHeight = 24.sp),
    bodyMedium = TextStyle(fontWeight = FontWeight.Normal, fontSize = 14.sp, lineHeight = 21.sp),
    bodySmall = TextStyle(fontWeight = FontWeight.Normal, fontSize = 12.sp, lineHeight = 17.sp),
    labelLarge = TextStyle(fontWeight = FontWeight.SemiBold, fontSize = 14.sp, lineHeight = 20.sp, letterSpacing = 0.2.sp),
    labelMedium = TextStyle(fontWeight = FontWeight.SemiBold, fontSize = 12.sp, lineHeight = 16.sp, letterSpacing = 0.6.sp),
    labelSmall = TextStyle(fontWeight = FontWeight.Medium, fontSize = 11.sp, lineHeight = 15.sp, letterSpacing = 0.6.sp)
)

/**
 * AndroWIN app theme: system dark-mode aware, Material You dynamic color on
 * Android 12+, brand palette fallback, unified shapes + typography.
 */
@Composable
fun AndroWinTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    content: @Composable () -> Unit
) {
    val colorScheme = when {
        Build.VERSION.SDK_INT >= Build.VERSION_CODES.S -> {
            val context = LocalContext.current
            if (darkTheme) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
        }
        darkTheme -> DarkColors
        else -> LightColors
    }

    MaterialTheme(
        colorScheme = colorScheme,
        shapes = AppShapes,
        typography = AppTypography,
        content = content
    )
}
