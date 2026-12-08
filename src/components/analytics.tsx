import Script from 'next/script'

// Google Analytics。計測 ID は環境変数 NEXT_PUBLIC_GA_ID で渡す。未設定なら
// 何も読み込まない (フォークして自分の環境に置いた場合に、他人の計測 ID へ
// アクセスが送られてしまうのを防ぐため、既定を「送らない」にしてある)。
const GA_ID_PATTERN = /^(G|UA|AW|DC)-[A-Za-z0-9-]+$/
const rawGaId = process.env.NEXT_PUBLIC_GA_ID?.trim()
const gaId = rawGaId && GA_ID_PATTERN.test(rawGaId) ? rawGaId : undefined

const Analytics: React.FC = () => {
  if (!gaId) return null
  return (
    <>
      <Script
        src={`https://www.googletagmanager.com/gtag/js?id=${encodeURIComponent(gaId)}`}
        strategy="afterInteractive"
      />
      <Script id="google-analytics" strategy="afterInteractive">
        {`
            window.dataLayer = window.dataLayer || [];
            function gtag(){window.dataLayer.push(arguments);}
            gtag('js', new Date());

            gtag('config', ${JSON.stringify(gaId)});
          `}
      </Script>
    </>
  )
}

export default Analytics
