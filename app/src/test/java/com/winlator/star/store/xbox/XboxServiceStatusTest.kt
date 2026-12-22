package com.winlator.star.store.xbox

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class XboxServiceStatusTest {
    private fun feed(signIn: String, other: String = "None") =
        """<?xml version="1.0"?><ServiceStatus><Status><Overall><State>Impacted</State></Overall></Status><CoreServices><Category><Id>23</Id>
           <Name>Account &amp; profile</Name><Status><Name>Impacted</Name><Id>2</Id></Status><Scenarios>
           <Scenario><Id>35053</Id><Status><Name>$other</Name><Id>1</Id></Status><Name>Signing in to multiple devices</Name></Scenario>
           <Scenario><Id>35048</Id><Status><Name>$signIn</Name><Id>2</Id></Status><Name>Sign-in</Name><Devices/></Scenario>
           </Scenarios></Category></CoreServices></ServiceStatus>"""

    @Test fun signInImpacted() = assertEquals(true, XboxServiceStatus.signInImpacted(feed("Impacted")))
    @Test fun anotherServiceIsNotSignIn() = assertEquals(false, XboxServiceStatus.signInImpacted(feed("None", other = "Impacted")))
    @Test fun notTheFeed() {
        assertNull(XboxServiceStatus.signInImpacted("<html>Sign in to this Wi-Fi</html>"))
        assertNull(XboxServiceStatus.signInImpacted("<ServiceStatus></ServiceStatus>"))
    }
}
