//
//  NetworkState.swift
//  remoteDisplaySenderHelper
//
//  Created by Taha Khetib on 01/12/2026.
//

import Foundation
import Network
import SystemConfiguration

enum NetworkConfigError : Error{
    case authorizationUnavailable
    case authCanceled
    case authDenied
    case authorizationFailed(OSStatus)
    case preferencesUnavailable(Int32)
    case serviceNotFound
    case protocolUnavailable(String?)
    case writeFailed(Int32)
}
struct NetworkState {
    
    var up:Bool
    var found:Bool
    var ip:String?
    var ipOk:Bool{
        return ip ?? "" == TargetNetworkConf.ip
    }
    var mask:String?
    var maskOK:Bool{
        return mask ?? "" == TargetNetworkConf.mask
    }

    var mtu:Int?
    var mtuOK:Bool{
        return mtu ?? TargetNetworkConf.defaultMTU == TargetNetworkConf.mtu
    }
    var isReady:Bool {
        return found &&
        ipOk
        maskOK
        mtuOK
    }

}

enum TargetNetworkConf {
    static let configMethod:CFString = kSCValNetIPv4ConfigMethodManual
    static let ip:String = "10.0.0.2"
    static let router:String = "10.0.0.1"
    static let mask:String = "255.255.0.0"
    static let mtu:Int32 = 65518
    static let defaultMTU = 1500
}



@Observable
class BridgeInspector {
    private let monitor = NWPathMonitor(requiredInterfaceType: .wiredEthernet)
    private let monitorQueue = DispatchQueue(label: "NetworkMonitorQueue")
    var bridgeInterfaceName:String = "bridge0"
    
    static let ipAddressKey = "Addresses"
    static let linkKey = "Active"
    static let maskKey = "SubnetMasks"
    
    
    let serviceAuthName = "system.services.systemconfiguration.network"
    
    
    private(set) var networkState:NetworkState
    init() {
        
        self.networkState = NetworkState(
            up: false, found: false
        )
    }
    
    private func bridgeInterfaceExists() -> SCNetworkInterface?{
        guard let interfaceList = SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] else{
            return nil
        }
        for interface in interfaceList {
            if let CFBsdName = SCNetworkInterfaceGetBSDName(interface){
                let bsdName = CFBsdName as String
                if bsdName == bridgeInterfaceName{
                    return interface
                }
            }
        }
        return nil
    }
    
    func startInterfaceMonitoring(){
        monitor.pathUpdateHandler = { [weak self] path in
            
            DispatchQueue.main.async {
                self?.checkBridgeParameters()
            }
        }
        
        monitor.start(queue: monitorQueue)
    }
    
    private func getBridgeMTU(interface:SCNetworkInterface) -> Int?{
        var mtuCur:Int32 = 0
        var mtuMin:Int32 = 0
        var mtuMax:Int32 = 0
        if SCNetworkInterfaceCopyMTU(interface,&mtuCur,&mtuMin,&mtuMax){
            return Int(mtuCur)
        }
        return nil
    }
    
    
    private func getBridgeIp(store:SCDynamicStore) -> String?{
        let CFinterface = SCDynamicStoreCopyValue(store,"State:/Network/Interface/\(bridgeInterfaceName)/IPv4" as CFString)
        
        let interfaceAddr = (CFinterface as? [String:Any])
        if let addresses = interfaceAddr?[BridgeInspector.ipAddressKey] as? [String] {
            return addresses.first
        }
        return nil
    }
    
    private func getBridgeStatus(store:SCDynamicStore) -> Bool{
        let CFLinkInfo = SCDynamicStoreCopyValue(store,"State:/Network/Interface/\(bridgeInterfaceName)/Link" as CFString)
        let linkInfo = (CFLinkInfo as? [String:Any])
        return linkInfo?[BridgeInspector.linkKey] as? Bool ?? false
    }
    
    private func getBridgeMask(store:SCDynamicStore) -> String?{
        let CFinterface = SCDynamicStoreCopyValue(store,"State:/Network/Interface/\(bridgeInterfaceName)/IPv4" as CFString)
        let interfaceAddr = (CFinterface as? [String:Any])
        if let masks = interfaceAddr?[BridgeInspector.maskKey] as? [String] {
            return masks.first
        }
        return nil
    }
    
    func checkBridgeParameters(){
        var nstate = NetworkState(up: false, found: false)
        networkState = nstate
        guard let store:SCDynamicStore = SCDynamicStoreCreate(nil, "remoteDisplay" as CFString,nil, nil) else{
            
            return
        }
        
        // Is UP ?
        let bridgeInterface:SCNetworkInterface? = bridgeInterfaceExists()
        nstate.found = bridgeInterface != nil
        nstate.up = getBridgeStatus(store: store)
        
        // IP CHECK
        nstate.ip = getBridgeIp(store: store)
        // Mask Check
        nstate.mask = getBridgeMask(store: store)
        
        // MTU CHECK
        if nstate.found{
            nstate.mtu = getBridgeMTU(interface: bridgeInterface!)
        }

    
        networkState = nstate
        
    }
    
    
    func askForAuthorization()-> AuthorizationRef?{
        var authRef:AuthorizationRef?
        let authStatus = AuthorizationCreate(nil,nil, [],&authRef)
        
        return authStatus == errAuthorizationSuccess ? authRef : nil
    }
    
    func requestNetworkRights(authRef:AuthorizationRef) -> OSStatus{
        serviceAuthName.withCString{ namePtr in
            var item = AuthorizationItem(name:namePtr,valueLength: 0, value:nil,flags: 0)
            return withUnsafeMutablePointer(to: &item, {itemPtr in
                var authRights = AuthorizationRights(count: 1, items: itemPtr)
                let flags: AuthorizationFlags = [.interactionAllowed, .extendRights, .preAuthorize]
                return AuthorizationCopyRights(authRef, &authRights, nil, flags, nil)
            })
        }
    }
    
    func findBridgeNetwork(in prefs: SCPreferences) -> SCNetworkService?{
        guard let networkPrefs = SCNetworkServiceCopyAll(prefs) as? [SCNetworkService] else{
            print("Error while fetching networkPref")
            return nil
        }
        
        for network in networkPrefs {
            guard let interfaceService = SCNetworkServiceGetInterface(network) else {continue}
            let interfaceName = SCNetworkInterfaceGetBSDName(interfaceService) as String?
            if interfaceName != nil && interfaceName == bridgeInterfaceName{
                return network
            }
        }
        return nil
    }
    
    
    func updateBridgeConfiguration() -> Bool?{
        guard let authRef :AuthorizationRef = askForAuthorization() else{
    
            print("Error while asking for Authorization")
            return false
        }
        defer { AuthorizationFree(authRef, []) }
        let status = requestNetworkRights(authRef: authRef)
        
        switch status {
        case errAuthorizationSuccess:
            break;
        case errAuthorizationDenied:
            print("Refused to give network ops")
            return false
            
        case errAuthorizationCanceled:
            print("cancelled network rights")
            return false
        default:
            print("Unknown error")
            return false
            
        }
        
        guard let prefs :SCPreferences = SCPreferencesCreateWithAuthorization(nil,"remoteDisplay" as CFString, nil,authRef)
        else{
            let configError = SCError()
            let stringError = String(cString: SCErrorString(configError))
            print("Error while asking for preferences \(stringError)")
            
            return false
        }
        guard let bridgeNetwork = findBridgeNetwork(in: prefs) else {
            print("Error while finding bridgeNetwork")
            return false
        }

        
        guard let netProtocol = SCNetworkServiceCopyProtocol(bridgeNetwork,kSCNetworkProtocolTypeIPv4)else{
            print("No NetProtocol")
            return false
        }
        
        guard let interfaceService = SCNetworkServiceGetInterface(bridgeNetwork) else{
            return false
        }
        guard let netConfiguration:[String:Any] = SCNetworkProtocolGetConfiguration(netProtocol) as? [String:Any] else{
            print("Error while retrvieving current configuration")
            return false
        }
        let result = writeBridgeInterfacePreferences(prefs: prefs, networkProtocol: netProtocol, interfaceService :interfaceService,netConfiguration: netConfiguration)
        return result
    }
    
    func writeBridgeInterfacePreferences(prefs:SCPreferences,networkProtocol: SCNetworkProtocol, interfaceService:SCNetworkInterface,netConfiguration:[String:Any]) -> Bool?{
        var modifiedNetConf = netConfiguration
        print("Modifying networkCOnfiguration")
        modifiedNetConf[kSCPropNetIPv4ConfigMethod as String] = kSCValNetIPv4ConfigMethodManual
        modifiedNetConf[kSCPropNetIPv4Addresses as String] = [TargetNetworkConf.ip as CFString]
        modifiedNetConf[kSCPropNetIPv4SubnetMasks as String]  = [TargetNetworkConf.mask as CFString]
        modifiedNetConf[kSCPropNetIPv4Router as String] = TargetNetworkConf.router as CFString
        
        
        
        let setConfig = SCNetworkProtocolSetConfiguration(networkProtocol, modifiedNetConf as CFDictionary)
        if (!setConfig){
            let configError = SCError()
            let stringError = String(cString: SCErrorString(configError))
            print("Error while setting netprotcol \(stringError)")
            return nil
        }
        print("Set netprotocol")
        
        let setMTU = SCNetworkInterfaceSetMTU(interfaceService, TargetNetworkConf.mtu)
        if !setMTU {
            let mtuError = SCError()
            let stringError = String(cString: SCErrorString(mtuError))
            print("Error while setting netprotcol \(stringError)")
            return nil
        }
        
        let commitPreferencesChanges = SCPreferencesCommitChanges(prefs)
        if (!commitPreferencesChanges){
            let configError = SCError()
            let stringError = String(cString: SCErrorString(configError))
            print("Error while committing changes \(stringError)")
            return nil
        }
        print("committed changes")
        let applyResult = SCPreferencesApplyChanges(prefs)
        return applyResult
    }
}
